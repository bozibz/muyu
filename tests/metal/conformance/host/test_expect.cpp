// SPDX-License-Identifier: BSD-2-Clause-Patent
// The arithmetic the conformance cases judge a GPU by, against values worked out by hand or printed in the specifications.
#include "../expect/Arithmetic.h"
#include "../expect/Block.h"
#include "../expect/Format.h"
#include "../expect/OutputMerger.h"
#include "../expect/Raster.h"
#include "../expect/Sampling.h"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>

using namespace expect;

#define CHECK(condition) ((condition) ? (void)0 : (printf("line %d: %s\n", __LINE__, #condition), exit(1)))

static bool near(double a, double b, double tolerance = 1e-6) { return std::fabs(a - b) <= tolerance; }

static const std::map<std::string, Format> formats = {
#define PIXEL_FORMAT(name, bytes, kind, traits, ...) {#name, {#name, bytes, Kind::kind, {__VA_ARGS__}}},
#include "../expect/PixelFormats.def"
};
static const std::map<std::string, Format> vertexFormats = {
#define VERTEX_FORMAT(name, bytes, kind, ...) {#name, {#name, bytes, Kind::kind, {__VA_ARGS__}}},
#include "../expect/VertexFormats.def"
};

static Texel decoded(const Format &format, uint64_t bits) {
    uint8_t bytes[16] = {};
    for (int i = 0; i < 8; i++) bytes[i] = uint8_t(bits >> 8 * i);
    return decode(format, bytes);
}

static void testFormats() {
    CHECK(formats.size() == 50 && vertexFormats.size() == 53);
    CHECK(near(decoded(formats.at("RGBA8Unorm"), 0xff804000)[1], 0x40 / 255.) && decoded(formats.at("RGBA8Unorm"), 0xff804000)[3] == 1);
    CHECK(near(decoded(formats.at("BGRA8Unorm"), 0x00ff0000)[0], 1) && decoded(formats.at("BGRA8Unorm"), 0x00ff0000)[3] == 0);
    CHECK((decoded(formats.at("A8Unorm"), 0xff) == Texel{0, 0, 0, 1}) && (decoded(formats.at("R8Unorm"), 0xff) == Texel{1, 0, 0, 1}));
    CHECK(decoded(formats.at("R8Snorm"), 0x80)[0] == -1 && decoded(formats.at("R8Snorm"), 0x81)[0] == -1 && decoded(formats.at("R8Snorm"), 0x7f)[0] == 1);
    CHECK(decoded(formats.at("R16Sint"), 0xfffe)[0] == -2 && decoded(formats.at("R32Uint"), 0xffffffff)[0] == 4294967295.);
    // Half floats: the largest, the smallest normal, a subnormal, minus two.
    CHECK(decoded(formats.at("R16Float"), 0x7bff)[0] == 65504 && decoded(formats.at("R16Float"), 0x0400)[0] == std::ldexp(1, -14));
    CHECK(decoded(formats.at("R16Float"), 0x0001)[0] == std::ldexp(1, -24) && decoded(formats.at("R16Float"), 0xc000)[0] == -2);
    // One in the short floats is the exponent 15: 0x3c0 in eleven bits, 0x1e0 in ten.
    CHECK((decoded(formats.at("RG11B10Float"), 0x3c0u | 0x3c0u << 11 | uint64_t(0x1e0) << 22) == Texel{1, 1, 1, 1}));
    CHECK((decoded(formats.at("RGB9E5Float"), uint64_t(16) << 27 | 256 | 128 << 9 | 511 << 18) == Texel{1, 0.5, 511 / 256., 1}));
    CHECK(near(decoded(formats.at("RGBA8Unorm_sRGB"), 0x80000080)[0], 0.2158605) && near(decoded(formats.at("RGBA8Unorm_sRGB"), 0x80000080)[3], 128 / 255.));
    CHECK((decoded(formats.at("B5G6R5Unorm"), 0xf800) == Texel{1, 0, 0, 1}) && (decoded(formats.at("BGR5A1Unorm"), 0x801f) == Texel{0, 0, 1, 1}));
    CHECK(near(decoded(formats.at("BGR10_XR"), 894u << 20 | 384)[0], 1) && decoded(formats.at("BGR10_XR"), 894u << 20 | 384)[2] == 0);
    CHECK((decoded(vertexFormats.at("Int1010102Normalized"), 0x401ffu | uint64_t(1) << 30) == Texel{1, 256 / 511., 0, 1}));
    for (auto &[name, format] : formats) {
        if (format.kind == Kind::SharedExponent) continue;
        for (double value : {0., 0.5, 1.}) {
            uint8_t bytes[16];
            encode(format, {value, value, value, value}, bytes);
            Texel back = decode(format, bytes);
            bool integer = format.kind == Kind::Uint || format.kind == Kind::Sint;
            for (int c = 0; c < 4; c++)
                if (format.channel[c].bits > 2) CHECK(integer ? back[c] == std::floor(value) : near(back[c], value, 1 / (std::ldexp(1, format.channel[c].bits) - 2)));
        }
    }
}

static void testRaster() {
    Triangle upper = {{{0, 0}, {4, 0}, {0, 4}}}, lower = {{{4, 0}, {4, 4}, {0, 4}}};
    CHECK(clockwise(upper) && covers(upper, {0, 0}) && !covers(upper, {4, 0}) && !covers(upper, {0, 4}));
    CHECK(!covers(upper, {2, 2}) && covers(lower, {2, 2}));        // the shared edge is on the left of the lower one
    CHECK(!covers(lower, {4, 2}) && !covers(lower, {2, 4}));       // right and bottom edges
    std::swap(upper[1], upper[2]);
    CHECK(!clockwise(upper) && covers(upper, {1, 0}) && covers(upper, {0, 1}) && !covers(upper, {2, 2}));
    CHECK(!covers({{{0, 0}, {1, 1}, {2, 2}}}, {1, 1}));
    Triangle plain = {{{0, 0}, {8, 0}, {0, 8}}};
    CHECK((weights(plain, {2, 4}) == std::array<double, 3>{0.25, 0.25, 0.5}));
    CHECK(interpolate(plain, {1, 1, 1}, {0, 8, 0}, {3, 2}) == 3);
    // Halfway along an edge from w 1 to w 3 lies a quarter of the way in space.
    CHECK(near(interpolate(plain, {1, 3, 1}, {0, 1, 0}, {4, 0}), 0.25));
}

static void testOutputMerger() {
    BlendInput in = {{0.8, 0.2, 0, 0.6}, {0.1, 0.2, 0.3, 0.4}, {0.4, 1, 0.5, 0.55}, {0.6, 0.7, 0.8, 0.9}};
    std::array<double, 4> mixed = blend({4, 5, 0, 1, 5, 0}, in);
    CHECK(near(mixed[0], 0.64) && near(mixed[1], 0.52) && near(mixed[2], 0.2) && near(mixed[3], 0.82));
    CHECK(near(blend({10, 0, 0, 10, 0, 0}, in)[0], 0.36) && near(blend({10, 0, 0, 10, 0, 0}, in)[3], 0.6));
    CHECK(near(blend({1, 1, 1, 1, 1, 2}, in)[0], 0.4) && near(blend({1, 1, 1, 1, 1, 2}, in)[3], -0.05));
    CHECK(near(blend({0, 0, 3, 0, 0, 4}, in)[0], 0.4) && near(blend({0, 0, 3, 0, 0, 4}, in)[3], 0.6));
    const double source0[] = {0, 1, 0.8, 0.2, 0.6, 0.4, 0.4, 0.6, 0.55, 0.45, 0.45, 0.6, 0.4, 0.9, 0.1, 0.1, 0.9, 0.4, 0.6};
    for (unsigned factor = 0; factor < blendFactors; factor++) CHECK(near(blendFactor(factor, in, 0), source0[factor]));

    const char *passing[] = {"", "<", "=", "<=", ">", "<>", "=>", "<=>"};
    for (unsigned function = 0; function < 8; function++)
        for (int incoming : {1, 2, 3}) {
            char relation = "<=>"[incoming - 1];
            CHECK(passes(function, incoming, 2) == (std::string(passing[function]).find(relation) != std::string::npos));
        }
    const uint8_t results[] = {0xff, 0, 0x5a, 0xff, 0xfe, 0, 0, 0xfe}, fromZero[] = {0, 0, 0x5a, 1, 0, 0xff, 1, 0xff};
    for (unsigned operation = 0; operation < 8; operation++) {
        CHECK(stencilOperation(operation, 0xff, 0x5a) == results[operation]);
        CHECK(stencilOperation(operation, 0, 0x5a) == fromZero[operation]);
    }
    bool written;
    CHECK(stencil({2, 5, 6, 2, 0x0f, 0xf0}, 0x1c, 0xac, true, written) == 0xac && written);     // the low halves are equal
    CHECK(stencil({2, 5, 6, 2, 0x0f, 0xf0}, 0x1c, 0xac, false, written) == 0x1c && !written);   // 0x1d, of which the mask keeps nothing
    CHECK(stencil({2, 5, 6, 2, 0xff, 0xff}, 0x1c, 0xac, true, written) == 0xe3 && !written);
}

static void testSampling() {
    const int wanted[AddressModes][5] = {{0, 0, 3, 3, 3}, {2, 0, 3, 3, 3}, {1, 3, 3, 0, 2}, {2, 0, 3, 3, 1}, {-1, -1, 3, -1, -1}, {-1, -1, 3, -1, -1}};
    const int indices[5] = {-3, -1, 3, 4, 6};
    for (unsigned mode = 0; mode < AddressModes; mode++)
        for (int i = 0; i < 5; i++) CHECK(texel(mode, indices[i], 4) == wanted[mode][i]);
    CHECK(nearest(Repeat, -0.01, 8) == 7 && nearest(ClampToZero, 1, 8) == outside);
    Mix mix = linear(ClampToEdge, 0.375, 4);
    CHECK(mix.first == 1 && mix.second == 2 && mix.weight == 0);
    mix = linear(Repeat, 0, 4);
    CHECK(mix.first == 3 && mix.second == 0 && mix.weight == 0.5);
    CHECK(levelOfDetail(2, 0, 0, 8) == 3 && near(levelOfDetail(3, 4, 0, 0), std::log2(5)));
    // The faces of the Metal specification's table: +x looks along -z to the right and -y down.
    FacePoint point = facePoint(2, -1, -1);
    CHECK(point.face == 0 && point.s == 0.75 && point.t == 0.75);
    point = facePoint(1, 4, 2);
    CHECK(point.face == 2 && point.s == 0.625 && point.t == 0.75);
    point = facePoint(-1, 2, -4);
    CHECK(point.face == 5 && point.s == 0.625 && point.t == 0.25);
}

static void testBlocks() {
    // From Mesa's u_format tests.
    const uint8_t bc1[] = {0xf2, 0xd7, 0xb0, 0x20, 0xae, 0x2c, 0x6f, 0x97}, bc1Clear[] = {0xff, 0x2f, 0xa4, 0x72, 0xeb, 0xb2, 0xbd, 0xbe};
    Block block = decodeBC1(bc1);
    CHECK(near(block[0][0], 0x99 / 255., 0.008) && near(block[0][1], 0xb0 / 255., 0.008) && near(block[1][2], 0x89 / 255., 0.008));
    CHECK(near(block[4][0], 0xd6 / 255., 0.008) && block[4][3] == 1);
    block = decodeBC1(bc1Clear);
    CHECK((block[0] == Texel{0, 0, 0, 0}) && near(block[1][1], 0xaa / 255., 0.008) && near(block[5][0], 0x29 / 255., 0.008));
    const uint8_t rising[] = {0, 255, 0b10001000, 0b11000110, 0b11111010, 0, 0, 0}, falling[] = {255, 0, 0b10001000, 0b11000110, 0b11111010, 0, 0, 0};
    CHECK(near(decodeBC4(rising)[2], 0.2) && decodeBC4(rising)[6] == 0 && decodeBC4(rising)[7] == 1);     // steps of a fifth, then 0 and 1
    CHECK(near(decodeBC4(falling)[2], 6 / 7.) && near(decodeBC4(falling)[7], 1 / 7.));
    // BC7 mode 6 from all zeros to all ones: the weight of an index is what is seen.
    uint8_t bc7[16] = {0x40};
    for (int bit : {14, 15, 16, 17, 18, 19, 20, 28, 29, 30, 31, 32, 33, 34, 42, 43, 44, 45, 46, 47, 48, 56, 57, 58, 59, 60, 61, 62, 64})
        bc7[bit / 8] |= uint8_t(1 << bit % 8);
    bc7[8] |= 0x20;                                        // the second texel's index is 2
    block = decodeBC7Mode6(bc7);
    CHECK(block[0][0] == 0 && near(block[1][0], ((9 * 255 + 32) >> 6) / 255.) && near(block[1][3], block[1][0]));
    const uint8_t etc[] = {0x8f, 0x00, 0xff, 0x00, 0, 0, 0, 0};
    block = decodeETC2Individual(etc);                     // modifier table 0, index 0: two more
    CHECK(near(block[0][0], (0x88 + 2) / 255.) && block[2][0] == 1 && near(block[0][1], 2 / 255.) && block[0][2] == 1);
    const uint8_t eac[] = {100, 0x20, 0, 0, 0, 0, 0, 0};
    CHECK(near(decodeEAC(eac, false)[0], (100 - 2 * 3) / 255.) && near(decodeEAC(eac, true)[0], (804 - 2 * 8 * 3) / 2047.));
}

static void testArithmetic() {
    CHECK(mulhi(0x80000000u, 6u) == 3 && mulhi(-1, 1) == -1 && addsat(0xfffffff0u, 0x20u) == ~0u && addsat(INT32_MAX, 1) == INT32_MAX);
    CHECK(subsat(1u, 2u) == 0 && subsat(INT32_MIN, 1) == INT32_MIN && absdiff(INT32_MIN, INT32_MAX) == ~0u);
    CHECK(hadd(-3, 0) == -2 && rhadd(~0u, ~0u) == ~0u && rhadd(1u, 2u) == 2 && reverse(1) == 0x80000000 && reverse(0x12) == 0x48000000);
    CHECK(extract(0xabcd1234u, 8, 12) == 0xd12 && extract(int32_t(0x00000800), 8, 4) == -8 && extract(5u, 3, 0) == 0 && extract(~0u, 0, 32) == ~0u);
    CHECK(insert(0xffffffff, 0x5, 4, 8) == 0xfffff05f && insert(7, 9, 0, 0) == 7 && insert(7, 9, 0, 32) == 9);
}

int main() {
    testFormats();
    testRaster();
    testOutputMerger();
    testSampling();
    testBlocks();
    testArithmetic();
}
