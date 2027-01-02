// SPDX-License-Identifier: BSD-2-Clause-Patent
// The functions of the shading language, each on the same operands here and on the GPU.
#import "../Gpu.h"
#include "../expect/Arithmetic.h"
#include <functional>

namespace {

struct Operands {
    uint32_t a, b;
    int32_t s, t;
    float x, y;
    uint32_t shift, bits;                                  // shift + bits is at most 32
    uint32_t padding[2];
};
static_assert(sizeof(Operands) == 40);

std::vector<Operands> operands() {
    const uint32_t edges[] = {0, 1, 2, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000, 0xfffffffe, 0xffffffff};
    std::mt19937 random(21);
    std::vector<Operands> all;
    for (uint32_t a : edges)
        for (uint32_t b : edges) all.push_back({a, b, int32_t(a), int32_t(b), 0, 0, 0, 0, {}});
    while (all.size() < 512) {
        uint32_t a = uint32_t(random()), b = uint32_t(random()) >> random() % 32;
        all.push_back({a, b, int32_t(a), int32_t(b), 0, 0, 0, 0, {}});
    }
    for (Operands &one : all) {
        one.x = std::ldexp(float(random() % 65536) / 32768 - 1, int(random() % 12) - 4);
        one.y = std::ldexp(float(random() % 65535 + 1) / 32768, int(random() % 12) - 4);
        one.shift = uint32_t(random() % 32);
        one.bits = uint32_t(random() % (33 - one.shift));
    }
    return all;
}

struct Test {
    const char *expression;                                // gives a uint
    std::function<uint32_t(const Operands &)> wanted;
};

// Runs every expression on every set of operands. Two results are floats that agree when close() says so, or else the same words.
void run(const std::vector<Test> &tests, bool (*close)(float got, float want) = nullptr) {
    auto same = [=](uint32_t a, uint32_t b) { return a == b || (close && close(std::bit_cast<float>(a), std::bit_cast<float>(b))); };
    auto show = [=](uint32_t word) {
        return close ? [NSString stringWithFormat:@"%.8g", std::bit_cast<float>(word)] : [NSString stringWithFormat:@"%#x", word];
    };
    NSMutableString *source = [NSMutableString stringWithString:@R"metal(
struct Operands { uint a, b; int s, t; float x, y; uint shift, bits, padding[2]; };
kernel void run(device const Operands *operands [[buffer(0)]], device uint *out [[buffer(1)]], constant uint &stride [[buffer(2)]],
                uint at [[thread_position_in_grid]]) {
    Operands given = operands[at];
    uint a = given.a, b = given.b, shift = given.shift, bits = given.bits;
    int s = given.s, t = given.t;
    float x = given.x, y = given.y;
    device uint *mine = out + at * stride;
)metal"];
    for (size_t i = 0; i < tests.size(); i++) [source appendFormat:@"    mine[%zu] = %s;\n", i, tests[i].expression];
    [source appendString:@"}\n"];
    std::vector<Operands> given = operands();
    id<MTLBuffer> in = buffer(given), out = buffer(given.size() * tests.size() * 4);
    dispatch(kernel(source), MTLSizeMake(given.size(), 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        uint32_t stride = uint32_t(tests.size());
        [encoder setBuffer:in offset:0 atIndex:0];
        [encoder setBuffer:out offset:0 atIndex:1];
        [encoder setBytes:&stride length:4 atIndex:2];
    });
    for (size_t test = 0; test < tests.size(); test++)
        for (size_t i = 0; i < given.size(); i++) {
            const Operands &o = given[i];
            uint32_t got = contents<uint32_t>(out)[i * tests.size() + test], want = tests[test].wanted(o);
            if (same(got, want)) continue;
            mismatch(@"%s is %@, not %@, for a=%#x b=%#x s=%d t=%d x=%g y=%g shift=%u bits=%u", tests[test].expression, show(got), show(want), o.a,
                     o.b, o.s, o.t, o.x, o.y, o.shift, o.bits);
            break;
        }
}

uint32_t bitsOf(float value) { return std::bit_cast<uint32_t>(value); }

}  // namespace

#define WANTED(expression) [](const Operands &o) { return uint32_t(expression); }

CASE("arithmetic.integers") {
    run({
        {"a + b", WANTED(o.a + o.b)},
        {"a * b", WANTED(o.a * o.b)},
        {"b ? a / b : 7", WANTED(o.b ? o.a / o.b : 7)},
        {"b ? a % b : 7", WANTED(o.b ? o.a % o.b : 7)},
        {"uint(t && t != -1 ? s / t : 7)", WANTED(o.t && o.t != -1 ? o.s / o.t : 7)},
        {"uint(t && t != -1 ? s % t : 7)", WANTED(o.t && o.t != -1 ? o.s % o.t : 7)},
        {"uint(s >> shift)", WANTED(o.s >> o.shift)},
        {"a << shift", WANTED(o.a << o.shift)},
        {"mulhi(a, b)", WANTED(expect::mulhi(o.a, o.b))},
        {"uint(mulhi(s, t))", WANTED(expect::mulhi(o.s, o.t))},
        {"addsat(a, b)", WANTED(expect::addsat(o.a, o.b))},
        {"uint(addsat(s, t))", WANTED(expect::addsat(o.s, o.t))},
        {"subsat(a, b)", WANTED(expect::subsat(o.a, o.b))},
        {"uint(subsat(s, t))", WANTED(expect::subsat(o.s, o.t))},
        {"absdiff(s, t)", WANTED(expect::absdiff(o.s, o.t))},
        {"uint(hadd(s, t))", WANTED(expect::hadd(o.s, o.t))},
        {"rhadd(a, b)", WANTED(expect::rhadd(o.a, o.b))},
        {"min(a, b) ^ uint(max(s, t))", WANTED(std::min(o.a, o.b) ^ uint32_t(std::max(o.s, o.t)))},
        {"uint(abs(s | 1))", WANTED(std::abs(o.s | 1))},
        {"clz(a)", WANTED(std::countl_zero(o.a))},
        {"ctz(a)", WANTED(std::countr_zero(o.a))},
        {"popcount(a)", WANTED(std::popcount(o.a))},
        {"reverse_bits(a)", WANTED(expect::reverse(o.a))},
        {"rotate(a, shift)", WANTED(std::rotl(o.a, int(o.shift)))},
        {"extract_bits(a, shift, bits)", WANTED(expect::extract(o.a, o.shift, o.bits))},
        {"uint(extract_bits(s, shift, bits))", WANTED(expect::extract(o.s, o.shift, o.bits))},
        {"insert_bits(a, b, shift, bits)", WANTED(expect::insert(o.a, o.b, o.shift, o.bits))},
        {"uint(char(a)) + uint(uchar(b))", WANTED(uint32_t(int8_t(o.a)) + uint8_t(o.b))},
        {"uint(short(a)) * uint(ushort(b))", WANTED(uint32_t(int16_t(o.a)) * uint16_t(o.b))},
        {"uint(ulong(a) * ulong(b) >> 17)", WANTED(uint64_t(o.a) * o.b >> 17)},
        {"uint((long(s) + long(t)) >> 1)", WANTED((int64_t(o.s) + o.t) >> 1)},
        {"uint(short2(short(a), short(b)).y) ^ as_type<uint>(ushort2(ushort(a), ushort(b)))",
         WANTED(uint32_t(int16_t(o.b)) ^ (uint32_t(uint16_t(o.a)) | uint32_t(uint16_t(o.b)) << 16))},
        {"select(a, b, s < t)", WANTED(o.s < o.t ? o.b : o.a)},
        {"uint(all(uint2(a, b) > uint2(b, 5))) + uint(any(int2(s, t) < 0)) * 2", WANTED((o.a > o.b && o.b > 5) + (o.s < 0 || o.t < 0) * 2)},
    });
}

CASE("arithmetic.floats") {
    // A few units in the last place more than table 8.2 of the shading language allows any of these.
    run({
        {"as_type<uint>(x + y)", WANTED(bitsOf(o.x + o.y))},
        {"as_type<uint>(x * y)", WANTED(bitsOf(o.x * o.y))},
        {"as_type<uint>(x / y)", WANTED(bitsOf(o.x / o.y))},
        {"as_type<uint>(fma(x, y, 0.75f))", WANTED(bitsOf(std::fma(o.x, o.y, 0.75f)))},
        {"as_type<uint>(sqrt(y))", WANTED(bitsOf(std::sqrt(o.y)))},
        {"as_type<uint>(rsqrt(y))", WANTED(bitsOf(1 / std::sqrt(o.y)))},
        {"as_type<uint>(floor(x))", WANTED(bitsOf(std::floor(o.x)))},
        {"as_type<uint>(rint(x))", WANTED(bitsOf(std::nearbyint(o.x)))},
        {"as_type<uint>(trunc(x) + ceil(x))", WANTED(bitsOf(std::trunc(o.x) + std::ceil(o.x)))},
        {"as_type<uint>(fract(y))", WANTED(bitsOf(o.y - std::floor(o.y)))},
        {"as_type<uint>(clamp(x, -0.5f, 0.5f) + saturate(x) + 2)", WANTED(bitsOf(std::clamp(o.x, -0.5f, 0.5f) + std::clamp(o.x, 0.f, 1.f) + 2))},
        {"as_type<uint>(mix(x, y, 0.25f) + 200)", WANTED(bitsOf(o.x + (o.y - o.x) * 0.25f + 200))},
        {"as_type<uint>(smoothstep(0.0f, 4.0f, y) + 1)",
         WANTED([&] { float at = std::clamp(o.y / 4, 0.f, 1.f); return bitsOf(at * at * (3 - 2 * at) + 1); }())},
        {"as_type<uint>(length(float3(x, y, 2)))", WANTED(bitsOf(std::sqrt(o.x * o.x + o.y * o.y + 4)))},
        {"as_type<uint>(dot(float4(y, 1, y, 2), float4(y, 3, 4, y)))", WANTED(bitsOf(o.y * o.y + 3 + 4 * o.y + 2 * o.y))},
        {"as_type<uint>((float2x2(x, 1, 2, y) * float2(3, y)).x + 9000)", WANTED(bitsOf(3 * o.x + 2 * o.y + 9000))},
        {"as_type<uint>(ldexp(y, 3))", WANTED(bitsOf(o.y * 8))},
        {"as_type<uint>(unpack_snorm2x16_to_float(a).x + 2)", WANTED(bitsOf(std::max(float(int16_t(o.a)) / 32767, -1.f) + 2))},
        {"as_type<uint>(x > 0 ? copysign(y, -x) : copysign(y, x))", WANTED(bitsOf(o.x > 0 || o.x < 0 || std::signbit(o.x) ? -o.y : o.y))},
    }, [](float got, float want) { return std::fabs(got - want) <= std::fabs(want) * 1.5e-6f; });
}

CASE("arithmetic.transcendental") {
    run({
        {"as_type<uint>(exp2(x * 0.125f))", WANTED(bitsOf(std::exp2(o.x * 0.125f)))},
        {"as_type<uint>(log2(y + 1.5f))", WANTED(bitsOf(std::log2(o.y + 1.5f)))},
        {"as_type<uint>(pow(y, 1.5f))", WANTED(bitsOf(std::pow(o.y, 1.5f)))},
        {"as_type<uint>(atan2(x, y) + 4)", WANTED(bitsOf(std::atan2(o.x, o.y) + 4))},
        {"as_type<uint>(tanh(x * 0.0625f))", WANTED(bitsOf(std::tanh(o.x * 0.0625f)))},
        {"as_type<uint>(asin(clamp(x, -0.9f, 0.9f)))", WANTED(bitsOf(std::asin(std::clamp(o.x, -0.9f, 0.9f))))},
        {"as_type<uint>(acos(clamp(x, -0.9f, 0.9f)))", WANTED(bitsOf(std::acos(std::clamp(o.x, -0.9f, 0.9f))))},
    }, [](float got, float want) { return std::fabs(got - want) < 2e-5f * std::max(1.f, std::fabs(want)); });
}

CASE("arithmetic.periodic") {
    // Within one turn, where table 8.2 bounds the absolute error.
    run({
        {"as_type<uint>(sin(x * 0.0234375f))", WANTED(bitsOf(std::sin(o.x * 0.0234375f)))},
        {"as_type<uint>(cos(x * 0.0234375f))", WANTED(bitsOf(std::cos(o.x * 0.0234375f)))},
        {"as_type<uint>(sinpi(x * 0.0078125f))", WANTED(bitsOf(float(std::sin(double(o.x) * 0.0078125 * M_PI))))},
    }, [](float got, float want) { return std::fabs(got - want) <= 0x1p-13f; });
}

CASE("arithmetic.limits") {
    // The precise functions of operands that are zero, infinite or NaN, or whose reciprocal is no normal number.
    MTLCompileOptions *options = [MTLCompileOptions new];
    options.mathMode = MTLMathModeSafe;
    options.mathFloatingPointFunctions = MTLMathFloatingPointFunctionsPrecise;
    const float values[] = {0, -0.f, 1, -1, 2, -3, 1e-15f, -7e-37f, 0x1p-126f, 1e38f, -2e38f, FLT_MAX, INFINITY, -INFINITY, NAN};
    std::vector<Float2> given;
    for (float x : values)
        for (float y : values) given.push_back({x, y});
    id<MTLBuffer> in = buffer(given), out = buffer(given.size() * sizeof(std::array<float, 4>));
    dispatch(kernel(library(@R"metal(
kernel void run(device const float2 *given [[buffer(0)]], device float4 *out [[buffer(1)]], uint at [[thread_position_in_grid]]) {
    float x = given[at].x, y = given[at].y;
    out[at] = float4(x / y, atan2(x, y), pow(x, y), 0);
}
)metal", options)), MTLSizeMake(given.size(), 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setBuffer:in offset:0 atIndex:0];
        [encoder setBuffer:out offset:0 atIndex:1];
    });
    // Within so many units of the last place. A result below the normal numbers may be zero.
    auto check = [](const char *function, float x, float y, float got, float want, float units) {
        if (bitsOf(got) == bitsOf(want) || (std::isnan(got) && std::isnan(want))) return;
        const bool close = std::fabs(got - want) <= units * 0x1p-23f * std::fabs(want) || (!got && std::fabs(want) < 0x1p-126f);
        expect(std::isfinite(want) && close && std::signbit(got) == std::signbit(want), @"%s is %.9g, not %.9g, for x=%.9g y=%.9g", function, got, want, x, y);
    };
    for (size_t i = 0; i < given.size(); i++) {
        const auto [x, y] = given[i];
        const auto [quotient, angle, power, none] = contents<std::array<float, 4>>(out)[i];
        check("x / y", x, y, quotient, x / y, std::fabs(x / y) < 0x1p-102f ? 4 : 0);            // the smaller ones are not corrected
        check("atan2(x, y)", x, y, angle, std::atan2(x, y), 6);
        // -INFINITY to a power that is not whole is NaN here, as for other negative numbers, and not what C has.
        if (x != -INFINITY || y == std::trunc(y)) check("pow(x, y)", x, y, power, std::pow(x, y), 16);
    }
}

CASE("arithmetic.conversions") {
    // Of values that need no rounding, whose direction is the device's choice.
    auto halved = [](const Operands &o) { return std::floor(o.x * 16) * 0.0625f; };
    run({
        {"uint(int(x))", WANTED(int32_t(o.x))},
        {"uint(y)", WANTED(o.y)},
        {"uint(int(half(floor(x * 16) * 0.0625f)))", [=](const Operands &o) { return uint32_t(int32_t(halved(o))); }},
        {"uint(as_type<ushort>(half(floor(x * 16) * 0.0625f)))",
         [=](const Operands &o) { return uint32_t(std::bit_cast<uint16_t>(__fp16(halved(o)))); }},
        {"as_type<uint>(float(a & 0xffffff))", WANTED(bitsOf(float(o.a & 0xffffff)))},
        {"as_type<uint>(float(s >> 8))", WANTED(bitsOf(float(o.s >> 8)))},
        {"pack_float_to_unorm4x8(float4(floor(saturate(y) * 255) / 255, 0, 1, 0.4))",
         WANTED(uint32_t(std::floor(std::clamp(o.y, 0.f, 1.f) * 255)) | 0xff0000 | 102u << 24)},
    });
}

CASE("arithmetic.control-flow") {
    // Loops with every way out, a switch that falls through, and values that differ from thread to thread all along.
    id<MTLComputePipelineState> state = kernel(@R"metal(
static uint collatz(uint n) {
    uint steps = 0;
    while (true) {
        if (n == 1) return steps;
        if (n & 1) { n = 3 * n + 1; steps++; continue; }
        n >>= 1;
        steps++;
    }
}
kernel void run(device uint *out [[buffer(0)]], uint at [[thread_position_in_grid]]) {
    uint total = collatz(at + 1), history[8] = {};
    for (uint i = 0; i < 20; i++) {
        if (i == at % 23) break;
        for (uint j = i; j < 8; j++) {
            if ((j ^ at) % 5 == 0) continue;
            history[j] += i + 1;
            if (history[j] > 30) break;
        }
    }
    switch (at % 6) {
    case 0: total += 1;
    case 1: total += 10; break;
    case 2: { do total += 3; while (total % 4); } break;
    case 4: out[at] = 12345; return;
    default: total ^= 0x5555;
    }
    thread uint *place = &history[at & 7];
    *place *= 7;
    for (uint i = 0; i < 8; i++) total = total * 31 + history[i];
    out[at] = total;
}
)metal");
    constexpr uint32_t threads = 3000;
    id<MTLBuffer> out = buffer(threads * 4);
    dispatch(state, MTLSizeMake(threads, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) { [encoder setBuffer:out offset:0 atIndex:0]; });
    for (uint32_t at = 0; at < threads; at++) {
        uint32_t total = 0, history[8] = {};
        for (uint32_t n = at + 1; n != 1; total++) n = n & 1 ? 3 * n + 1 : n / 2;
        for (uint32_t i = 0; i < 20 && i != at % 23; i++)
            for (uint32_t j = i; j < 8; j++) {
                if ((j ^ at) % 5 == 0) continue;
                history[j] += i + 1;
                if (history[j] > 30) break;
            }
        uint32_t kind = at % 6;
        if (kind == 0) total += 11;
        else if (kind == 1) total += 10;
        else if (kind == 2) do total += 3; while (total % 4);
        else if (kind != 4) total ^= 0x5555;
        history[at & 7] *= 7;
        for (uint32_t value : history) total = total * 31 + value;
        if (kind == 4) total = 12345;
        require(contents<uint32_t>(out)[at] == total, @"thread %u has %u, not %u", at, contents<uint32_t>(out)[at], total);
    }
}
