// SPDX-License-Identifier: BSD-2-Clause-Patent
// Metal's integer functions on the CPU, where C++ has no function of the same meaning.
#pragma once
#include <algorithm>
#include <bit>
#include <cstdint>

namespace expect {

constexpr uint32_t mulhi(uint32_t a, uint32_t b) { return uint32_t(uint64_t(a) * b >> 32); }
constexpr int32_t mulhi(int32_t a, int32_t b) { return int32_t(int64_t(a) * b >> 32); }
constexpr uint32_t addsat(uint32_t a, uint32_t b) { return a > ~b ? ~0u : a + b; }
constexpr int32_t addsat(int32_t a, int32_t b) { return int32_t(std::clamp<int64_t>(int64_t(a) + b, INT32_MIN, INT32_MAX)); }
constexpr uint32_t subsat(uint32_t a, uint32_t b) { return a < b ? 0 : a - b; }
constexpr int32_t subsat(int32_t a, int32_t b) { return int32_t(std::clamp<int64_t>(int64_t(a) - b, INT32_MIN, INT32_MAX)); }
constexpr uint32_t absdiff(int32_t a, int32_t b) { return uint32_t(a > b ? int64_t(a) - b : int64_t(b) - a); }
constexpr int32_t hadd(int32_t a, int32_t b) { return int32_t((int64_t(a) + b) >> 1); }
constexpr uint32_t rhadd(uint32_t a, uint32_t b) { return uint32_t((uint64_t(a) + b + 1) >> 1); }
constexpr uint32_t reverse(uint32_t value) {
    uint32_t result = 0;
    for (int i = 0; i < 32; i++) result |= (value >> i & 1) << (31 - i);
    return result;
}
// offset and bits are below 32 and do not reach past the value.
constexpr uint32_t extract(uint32_t value, uint32_t offset, uint32_t bits) { return bits ? value >> offset & (~0u >> (32 - bits)) : 0; }
constexpr int32_t extract(int32_t value, uint32_t offset, uint32_t bits) {
    return bits ? int32_t(uint32_t(value) << (32 - bits - offset)) >> (32 - bits) : 0;
}
constexpr uint32_t insert(uint32_t base, uint32_t value, uint32_t offset, uint32_t bits) {
    uint32_t mask = bits ? (~0u >> (32 - bits)) << offset : 0;
    return (base & ~mask) | (value << offset & mask);
}

}  // namespace expect
