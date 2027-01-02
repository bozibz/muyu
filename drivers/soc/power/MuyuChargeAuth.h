// SPDX-License-Identifier: BSD-2-Clause-Patent
// Freestanding SHA-256 / HMAC-SHA256 (FIPS 180-4 / RFC 2104) and Xiaomi MiPPS adapter/gauge
// authentication helpers for Xiaomi Pad 7 Pro (muyu, SM8635).
// Public protocol constants referenced from UniXNU-sheng ShengChargeAuth.c (BSD-2-Clause-Patent).
// Pure freestanding C++20 header: zero libc, zero heap allocations.
#pragma once

#include <stddef.h>
#include <stdint.h>

#if defined(__APPLE__) && defined(KERNEL)
#define MUYU_AUTH_RO_CONST __attribute__((section("__DATA_CONST,__const")))
#else
#define MUYU_AUTH_RO_CONST
#endif

namespace muyupower::mippsauth {

constexpr uint32_t kSeedCount = 10u;
constexpr uint32_t kGaugeKeyCount = 2u;

static inline uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

static inline uint32_t loadBe32(const uint8_t *p)
{
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

static inline void storeBe32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}

static inline void storeBe64(uint8_t *p, uint64_t v)
{
    storeBe32(p, static_cast<uint32_t>(v >> 32));
    storeBe32(p + 4, static_cast<uint32_t>(v));
}

static inline void secureZero(void *ptr, size_t len)
{
    volatile uint8_t *p = static_cast<volatile uint8_t *>(ptr);
    for (size_t i = 0; i < len; ++i) p[i] = 0u;
}

static inline bool ctEqual(const uint8_t *a, const uint8_t *b, size_t len)
{
    if (!a || !b) return false;
    uint8_t diff = 0u;
    for (size_t i = 0; i < len; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    return diff == 0u;
}

// VDM wire encoding: each 32-bit word is byte-swapped into little-endian wire order.
static inline void vdmBytesToWords(const uint8_t bytes[16], uint32_t out[4])
{
    for (uint32_t i = 0u; i < 4u; ++i) {
        const uint32_t o = i * 4u;
        out[i] = static_cast<uint32_t>(bytes[o + 3u]) |
                 (static_cast<uint32_t>(bytes[o + 2u]) << 8) |
                 (static_cast<uint32_t>(bytes[o + 1u]) << 16) |
                 (static_cast<uint32_t>(bytes[o + 0u]) << 24);
    }
}

static inline void vdmWordsToBytes(const uint32_t words[4], uint8_t out[16])
{
    for (uint32_t i = 0u; i < 4u; ++i) {
        storeBe32(out + i * 4u, words[i]);
    }
}

struct Sha256 {
    uint32_t h[8];
    uint8_t buf[64];
    uint32_t bufLen;
    uint64_t totalBits;

    void init()
    {
        h[0] = 0x6a09e667u; h[1] = 0xbb67ae85u; h[2] = 0x3c6ef372u; h[3] = 0xa54ff53au;
        h[4] = 0x510e527fu; h[5] = 0x9b05688cu; h[6] = 0x1f83d9abu; h[7] = 0x5be0cd19u;
        bufLen = 0u;
        totalBits = 0ULL;
    }

    void compress(const uint8_t block[64])
    {
        static const uint32_t k[64] MUYU_AUTH_RO_CONST = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
        };
        uint32_t w[64];
        for (uint32_t i = 0u; i < 16u; ++i) w[i] = loadBe32(block + i * 4u);
        for (uint32_t i = 16u; i < 64u; ++i) {
            const uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
            const uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
            w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (uint32_t i = 0u; i < 64u; ++i) {
            const uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = hh + S1 + ch + k[i] + w[i];
            const uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = S0 + maj;
            hh = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
        secureZero(w, sizeof w);
    }

    void update(const uint8_t *data, size_t len)
    {
        if (!data || len == 0u) return;
        totalBits += static_cast<uint64_t>(len) * 8ULL;
        size_t pos = 0u;
        if (bufLen > 0u) {
            const size_t need = 64u - bufLen;
            const size_t take = len < need ? len : need;
            for (size_t i = 0u; i < take; ++i) buf[bufLen + i] = data[i];
            bufLen += static_cast<uint32_t>(take);
            pos += take;
            if (bufLen == 64u) {
                compress(buf);
                bufLen = 0u;
            }
        }
        while (pos + 64u <= len) {
            compress(data + pos);
            pos += 64u;
        }
        while (pos < len) {
            buf[bufLen++] = data[pos++];
        }
    }

    void finish(uint8_t digest[32])
    {
        buf[bufLen++] = 0x80u;
        if (bufLen > 56u) {
            while (bufLen < 64u) buf[bufLen++] = 0u;
            compress(buf);
            bufLen = 0u;
        }
        while (bufLen < 56u) buf[bufLen++] = 0u;
        storeBe64(buf + 56, totalBits);
        compress(buf);
        for (uint32_t i = 0u; i < 8u; ++i) storeBe32(digest + i * 4u, h[i]);
        secureZero(buf, sizeof buf);
        secureZero(h, sizeof h);
    }
};

static inline void sha256(const uint8_t *data, size_t len, uint8_t digest[32])
{
    Sha256 ctx;
    ctx.init();
    ctx.update(data, len);
    ctx.finish(digest);
}

static inline void hmacSha256(const uint8_t *key, size_t keyLen,
                              const uint8_t *msg, size_t msgLen,
                              uint8_t digest[32])
{
    uint8_t kBlock[64] = {};
    if (keyLen > 64u) {
        sha256(key, keyLen, kBlock);
    } else if (key && keyLen > 0u) {
        for (size_t i = 0u; i < keyLen; ++i) kBlock[i] = key[i];
    }

    uint8_t ipad[64], opad[64];
    for (uint32_t i = 0u; i < 64u; ++i) {
        ipad[i] = static_cast<uint8_t>(kBlock[i] ^ 0x36u);
        opad[i] = static_cast<uint8_t>(kBlock[i] ^ 0x5cu);
    }
    secureZero(kBlock, sizeof kBlock);

    uint8_t inner[32];
    Sha256 ctx;
    ctx.init();
    ctx.update(ipad, 64u);
    if (msg && msgLen > 0u) ctx.update(msg, msgLen);
    ctx.finish(inner);

    ctx.init();
    ctx.update(opad, 64u);
    ctx.update(inner, 32u);
    ctx.finish(digest);

    secureZero(ipad, sizeof ipad);
    secureZero(opad, sizeof opad);
    secureZero(inner, sizeof inner);
}

// Public protocol constants from ShengChargeAuth.c (BSD-2-Clause-Patent).
static inline uint8_t hexNibble(char c)
{
    if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(c - 'A' + 10);
    return 0u;
}

static inline void unhex(uint8_t *out, const char *hex, size_t byteCount)
{
    for (size_t i = 0u; i < byteCount; ++i) {
        out[i] = static_cast<uint8_t>((hexNibble(hex[2u * i]) << 4) | hexNibble(hex[2u * i + 1u]));
    }
}

static const char *const kGaugeKeys[kGaugeKeyCount] MUYU_AUTH_RO_CONST = {
    "45f0f5a023b09a7437d9b85a6ea2033539321d5437b9543f3f2292e0c966d675",
    "02b3a85ea4c1a6db6fbd1fd5767c1a42314f37ba7c9460c9ed79a12bb2b5d99c",
};

static const char *const kSessionSeeds[kSeedCount] MUYU_AUTH_RO_CONST = {
    "d6e9770506c7f5f4df7a40008c7467b8", "09604eb9ad37e17bd6b2a4f2a3515984",
    "f6295ce3bde8678c9ffeab616098aba0", "ae0c8ee9b05ba233799badcb9fa22b41",
    "56b7470c9d6f22ca003e40326fa77eb5", "6019b457cd77fd5fedffdc3d0ed06106",
    "09e47c32760fb2facfc5843df0716465", "a601934c1403bfd955ebd77f509ba17f",
    "3e02b44e19dc24f438e62f026ade4aa7", "343d6b41b900beb4c8bf0e8fa7df8c13",
};

static const char *const kAdapterKeys[kSeedCount] MUYU_AUTH_RO_CONST = {
    "5c4d4179da1501ed11747492e26083d96b8fbc73c82e7bdf5d3255c2a036a1dc",
    "4554ea907fc3250d2078bd6277d6cf0cb823e62258d087378af29c466b101026",
    "83d30625cb0f7ce6d49649ff4cfcf9cebe62469b57e31ba62d01de2810ff621a",
    "a1447305166b4a786df5ddd707a8360a7328ced7038487607fa21128a15d1864",
    "e4fb00afd15186af1a44502005d3d1b0b1e9d1a636a51c26349422e7dbadc273",
    "46b8cae9a46a3254ee551282cf07b7bb6b2ef12bf615463c239bb63b984e42a9",
    "eaf45b6ff3ccce769e82bd0b007b69c406a66b98f427a2bbe455d1ffcb1ecdcc",
    "e787db568b7d704d29cc50a2bb1e971f6f1fd7fe9604deb4d4a1a7a72c63ff42",
    "b5f704a75d0db54a0b5e731779949b321105adc9d5c0858c50efc9bf92892cf4",
    "df47cc3249833bdefeb4a04a257489fc7500d827b2b66b2689bded7ffe49465e",
};

static inline void sessionSeedBytes(uint32_t seedIndex, uint8_t out[16])
{
    unhex(out, kSessionSeeds[seedIndex % kSeedCount], 16u);
}

static inline void sessionSeedVdmWords(uint32_t seedIndex, uint32_t out[4])
{
    uint8_t seed[16];
    sessionSeedBytes(seedIndex, seed);
    vdmBytesToWords(seed, out);
    secureZero(seed, sizeof seed);
}

static inline bool verifyGaugeDigest(const uint8_t challenge[32], const uint8_t response[32])
{
    if (!challenge || !response) return false;
    uint8_t key[32], digest[32];
    bool matched = false;
    for (uint32_t i = 0u; i < kGaugeKeyCount; ++i) {
        unhex(key, kGaugeKeys[i], 32u);
        hmacSha256(key, 32u, challenge, 32u, digest);
        matched = matched || ctEqual(digest, response, 32u);
    }
    secureZero(key, sizeof key);
    secureZero(digest, sizeof digest);
    return matched;
}

static inline void computeAdapterDigest(uint32_t seedIndex, const uint8_t challenge[16],
                                        uint32_t adapterId, uint8_t digestOut[32])
{
    uint8_t key[32], msg[20];
    for (uint32_t i = 0u; i < 16u; ++i) msg[i] = challenge[i];
    storeBe32(msg + 16, adapterId);
    unhex(key, kAdapterKeys[seedIndex % kSeedCount], 32u);
    hmacSha256(key, 32u, msg, sizeof msg, digestOut);
    secureZero(key, sizeof key);
    secureZero(msg, sizeof msg);
}

static inline bool verifyAdapterDigest(uint32_t seedIndex, const uint8_t challenge[16],
                                       uint32_t adapterId, const uint8_t expected[16],
                                       uint8_t reverseDigestOut[16])
{
    if (!challenge || !expected) return false;
    uint8_t digest[32];
    computeAdapterDigest(seedIndex, challenge, adapterId, digest);
    const bool ok = ctEqual(expected, digest, 16u);
    if (reverseDigestOut) {
        for (uint32_t i = 0u; i < 16u; ++i) reverseDigestOut[i] = digest[16u + i];
    }
    secureZero(digest, sizeof digest);
    return ok;
}

}  // namespace muyupower::mippsauth
