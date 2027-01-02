// SPDX-License-Identifier: BSD-2-Clause-Patent
// Self-contained, pure-integer, constant-time cryptographic primitives for AppleKeyStoreState.
//
// Freestanding C++17 (uses only <stddef.h>, <stdint.h>, <string.h>; zero heap, zero FP/NEON,
// zero secret-dependent lookup tables or branches):
//   - SHA-256 (FIPS 180-4) and HMAC-SHA-256 (RFC 2104)
//   - PBKDF2-HMAC-SHA-256 (RFC 2898 / RFC 7914)
//   - Constant-time algebraic AES-256 (FIPS 197) and AES-256 Key Wrap (RFC 3394)
//   - BLAKE2b (RFC 7693) and Argon2id v1.3 single-lane (RFC 9106)
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace unixnu::aks_crypto {

inline void wipeMemory(void *ptr, size_t n) {
    if (!ptr || !n) return;
    volatile uint8_t *p = static_cast<volatile uint8_t *>(ptr);
    while (n--) *p++ = 0;
}

inline bool ctEqual(const uint8_t *a, const uint8_t *b, size_t n) {
    uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    return diff == 0;
}

inline uint32_t loadBe32(const uint8_t p[4]) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline void storeBe32(uint8_t p[4], uint32_t v) {
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}

inline uint64_t loadBe64(const uint8_t p[8]) {
    return (static_cast<uint64_t>(loadBe32(p)) << 32) | static_cast<uint64_t>(loadBe32(p + 4));
}

inline void storeBe64(uint8_t p[8], uint64_t v) {
    storeBe32(p, static_cast<uint32_t>(v >> 32));
    storeBe32(p + 4, static_cast<uint32_t>(v));
}

inline uint32_t loadLe32(const uint8_t p[4]) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline void storeLe32(uint8_t p[4], uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

inline uint64_t loadLe64(const uint8_t p[8]) {
    return static_cast<uint64_t>(loadLe32(p)) | (static_cast<uint64_t>(loadLe32(p + 4)) << 32);
}

inline void storeLe64(uint8_t p[8], uint64_t v) {
    storeLe32(p, static_cast<uint32_t>(v));
    storeLe32(p + 4, static_cast<uint32_t>(v >> 32));
}

inline uint32_t rotr32(uint32_t v, unsigned n) {
    return (v >> n) | (v << (32u - n));
}

inline uint64_t rotr64(uint64_t v, unsigned n) {
    return (v >> n) | (v << (64u - n));
}

inline uint8_t rotl8(uint8_t v, unsigned n) {
    return static_cast<uint8_t>((v << n) | (v >> (8u - n)));
}

// ---- SHA-256 (FIPS 180-4) ------------------------------------------------------------------

class Sha256 {
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    uint8_t buffer[64] = {};
    uint64_t total = 0;
    size_t fill = 0;

    void block(const uint8_t *p) {
        static const uint32_t k[64] = {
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
        for (unsigned i = 0; i < 16; ++i) w[i] = loadBe32(p + i * 4);
        for (unsigned i = 16; i < 64; ++i) {
            uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t s[8];
        for (unsigned i = 0; i < 8; ++i) s[i] = h[i];
        for (unsigned i = 0; i < 64; ++i) {
            uint32_t t1 = s[7] + (rotr32(s[4], 6) ^ rotr32(s[4], 11) ^ rotr32(s[4], 25)) +
                          ((s[4] & s[5]) ^ (~s[4] & s[6])) + k[i] + w[i];
            uint32_t t2 = (rotr32(s[0], 2) ^ rotr32(s[0], 13) ^ rotr32(s[0], 22)) +
                          ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
            for (unsigned j = 7; j > 0; --j) s[j] = s[j - 1];
            s[4] += t1;
            s[0] = t1 + t2;
        }
        for (unsigned i = 0; i < 8; ++i) h[i] += s[i];
        wipeMemory(w, sizeof w);
        wipeMemory(s, sizeof s);
    }

public:
    ~Sha256() {
        wipeMemory(h, sizeof h);
        wipeMemory(buffer, sizeof buffer);
    }
    void update(const void *data, size_t n) {
        if (!data || !n) return;
        const uint8_t *p = static_cast<const uint8_t *>(data);
        total += n;
        while (n) {
            if (!fill && n >= sizeof buffer) {
                block(p);
                p += sizeof buffer;
                n -= sizeof buffer;
                continue;
            }
            size_t take = (sizeof buffer - fill < n) ? (sizeof buffer - fill) : n;
            memcpy(buffer + fill, p, take);
            fill += take;
            p += take;
            n -= take;
            if (fill == sizeof buffer) {
                block(buffer);
                fill = 0;
            }
        }
    }
    void final(uint8_t out[32]) {
        uint64_t bits = total * 8u;
        const uint8_t one = 0x80u, zero = 0u;
        update(&one, 1);
        while (fill != 56) update(&zero, 1);
        uint8_t lenBytes[8];
        storeBe64(lenBytes, bits);
        update(lenBytes, 8);
        for (unsigned i = 0; i < 8; ++i) storeBe32(out + i * 4, h[i]);
    }
};

inline void sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    Sha256 ctx;
    if (data && len) ctx.update(data, len);
    ctx.final(out);
}

// ---- HMAC-SHA-256 (RFC 2104) & PBKDF2-HMAC-SHA-256 (RFC 2898) ------------------------------

inline void hmacSha256(const uint8_t *key, size_t keyLen, const uint8_t *msg, size_t msgLen,
                       uint8_t out[32]) {
    uint8_t kBlock[64];
    memset(kBlock, 0, sizeof kBlock);
    if (key && keyLen > 64) {
        sha256(key, keyLen, kBlock);
    } else if (key && keyLen) {
        memcpy(kBlock, key, keyLen);
    }
    uint8_t pad[64];
    for (size_t i = 0; i < 64; ++i) pad[i] = static_cast<uint8_t>(kBlock[i] ^ 0x36u);
    uint8_t inner[32];
    {
        Sha256 h;
        h.update(pad, 64);
        if (msg && msgLen) h.update(msg, msgLen);
        h.final(inner);
    }
    for (size_t i = 0; i < 64; ++i) pad[i] = static_cast<uint8_t>(kBlock[i] ^ 0x5cu);
    {
        Sha256 h;
        h.update(pad, 64);
        h.update(inner, 32);
        h.final(out);
    }
    wipeMemory(kBlock, sizeof kBlock);
    wipeMemory(pad, sizeof pad);
    wipeMemory(inner, sizeof inner);
}

inline bool pbkdf2HmacSha256(const uint8_t *password, size_t passwordLen,
                             const uint8_t *salt, size_t saltLen,
                             uint32_t iterations, uint8_t *out, size_t outLen) {
    if (!out || !outLen || iterations == 0) return false;
    if ((passwordLen && !password) || (saltLen && !salt)) return false;
    const size_t blocks = (outLen + 31u) / 32u;
    if (blocks > 0xffffffffULL) return false;
    uint8_t u[32], t[32], idx[4];
    for (uint32_t b = 1; b <= static_cast<uint32_t>(blocks); ++b) {
        storeBe32(idx, b);
        uint8_t kBlock[64];
        memset(kBlock, 0, sizeof kBlock);
        if (passwordLen > 64) sha256(password, passwordLen, kBlock);
        else if (passwordLen) memcpy(kBlock, password, passwordLen);
        uint8_t ipad[64], opad[64];
        for (size_t i = 0; i < 64; ++i) {
            ipad[i] = static_cast<uint8_t>(kBlock[i] ^ 0x36u);
            opad[i] = static_cast<uint8_t>(kBlock[i] ^ 0x5cu);
        }
        uint8_t inner[32];
        {
            Sha256 h;
            h.update(ipad, 64);
            if (saltLen) h.update(salt, saltLen);
            h.update(idx, 4);
            h.final(inner);
        }
        {
            Sha256 h;
            h.update(opad, 64);
            h.update(inner, 32);
            h.final(u);
        }
        memcpy(t, u, 32);
        for (uint32_t iter = 1; iter < iterations; ++iter) {
            {
                Sha256 h;
                h.update(ipad, 64);
                h.update(u, 32);
                h.final(inner);
            }
            {
                Sha256 h;
                h.update(opad, 64);
                h.update(inner, 32);
                h.final(u);
            }
            for (size_t i = 0; i < 32; ++i) t[i] ^= u[i];
        }
        const size_t off = static_cast<size_t>(b - 1u) * 32u;
        const size_t take = (outLen - off < 32u) ? (outLen - off) : 32u;
        memcpy(out + off, t, take);
        wipeMemory(kBlock, sizeof kBlock);
        wipeMemory(ipad, sizeof ipad);
        wipeMemory(opad, sizeof opad);
        wipeMemory(inner, sizeof inner);
    }
    wipeMemory(u, sizeof u);
    wipeMemory(t, sizeof t);
    return true;
}

// ---- Constant-time algebraic AES-256 (FIPS 197, zero lookup tables) ------------------------

class Aes256 {
    uint8_t roundKeys[15][16] = {};

    static uint8_t gfMul(uint8_t a, uint8_t b) {
        uint8_t res = 0;
        for (unsigned i = 0; i < 8; ++i) {
            uint8_t mask = static_cast<uint8_t>(-(b & 1u));
            res ^= static_cast<uint8_t>(a & mask);
            uint8_t hi = static_cast<uint8_t>(-((a >> 7) & 1u));
            a = static_cast<uint8_t>((a << 1) ^ (0x1bu & hi));
            b >>= 1;
        }
        return res;
    }

    // Multiplicative inverse in GF(2^8) via x^254 (branchless, maps 0 -> 0).
    static uint8_t gfInv(uint8_t x) {
        uint8_t x2 = gfMul(x, x);
        uint8_t x3 = gfMul(x2, x);
        uint8_t x6 = gfMul(x3, x3);
        uint8_t x12 = gfMul(x6, x6);
        uint8_t x15 = gfMul(x12, x3);
        uint8_t x30 = gfMul(x15, x15);
        uint8_t x60 = gfMul(x30, x30);
        uint8_t x120 = gfMul(x60, x60);
        uint8_t x126 = gfMul(x120, x6);
        uint8_t x127 = gfMul(x126, x);
        return gfMul(x127, x127);
    }

    static uint8_t sbox(uint8_t x) {
        uint8_t b = gfInv(x);
        return static_cast<uint8_t>(b ^ rotl8(b, 1) ^ rotl8(b, 2) ^ rotl8(b, 3) ^ rotl8(b, 4) ^ 0x63u);
    }

    static uint8_t invSbox(uint8_t y) {
        uint8_t b = static_cast<uint8_t>(rotl8(y, 1) ^ rotl8(y, 3) ^ rotl8(y, 6) ^ 0x05u);
        return gfInv(b);
    }

    static void addRoundKey(uint8_t s[16], const uint8_t rk[16]) {
        for (unsigned i = 0; i < 16; ++i) s[i] ^= rk[i];
    }

    static void shiftRows(uint8_t s[16]) {
        uint8_t t[16];
        t[0] = s[0];   t[1] = s[5];   t[2] = s[10];  t[3] = s[15];
        t[4] = s[4];   t[5] = s[9];   t[6] = s[14];  t[7] = s[3];
        t[8] = s[8];   t[9] = s[13];  t[10] = s[2];  t[11] = s[7];
        t[12] = s[12]; t[13] = s[1];  t[14] = s[6];  t[15] = s[11];
        memcpy(s, t, 16);
    }

    static void invShiftRows(uint8_t s[16]) {
        uint8_t t[16];
        t[0] = s[0];   t[1] = s[13];  t[2] = s[10];  t[3] = s[7];
        t[4] = s[4];   t[5] = s[1];   t[6] = s[14];  t[7] = s[11];
        t[8] = s[8];   t[9] = s[5];   t[10] = s[2];  t[11] = s[15];
        t[12] = s[12]; t[13] = s[9];  t[14] = s[6];  t[15] = s[3];
        memcpy(s, t, 16);
    }

    static void mixColumns(uint8_t s[16]) {
        for (unsigned c = 0; c < 4; ++c) {
            uint8_t *col = s + c * 4;
            uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
            col[0] = static_cast<uint8_t>(gfMul(a0, 2) ^ gfMul(a1, 3) ^ a2 ^ a3);
            col[1] = static_cast<uint8_t>(a0 ^ gfMul(a1, 2) ^ gfMul(a2, 3) ^ a3);
            col[2] = static_cast<uint8_t>(a0 ^ a1 ^ gfMul(a2, 2) ^ gfMul(a3, 3));
            col[3] = static_cast<uint8_t>(gfMul(a0, 3) ^ a1 ^ a2 ^ gfMul(a3, 2));
        }
    }

    static void invMixColumns(uint8_t s[16]) {
        for (unsigned c = 0; c < 4; ++c) {
            uint8_t *col = s + c * 4;
            uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
            col[0] = static_cast<uint8_t>(gfMul(a0, 14) ^ gfMul(a1, 11) ^ gfMul(a2, 13) ^ gfMul(a3, 9));
            col[1] = static_cast<uint8_t>(gfMul(a0, 9) ^ gfMul(a1, 14) ^ gfMul(a2, 11) ^ gfMul(a3, 13));
            col[2] = static_cast<uint8_t>(gfMul(a0, 13) ^ gfMul(a1, 9) ^ gfMul(a2, 14) ^ gfMul(a3, 11));
            col[3] = static_cast<uint8_t>(gfMul(a0, 11) ^ gfMul(a1, 13) ^ gfMul(a2, 9) ^ gfMul(a3, 14));
        }
    }

public:
    explicit Aes256(const uint8_t key[32]) {
        uint8_t w[60][4];
        for (unsigned i = 0; i < 8; ++i) memcpy(w[i], key + i * 4, 4);
        uint8_t rcon = 1;
        for (unsigned i = 8; i < 60; ++i) {
            uint8_t temp[4];
            memcpy(temp, w[i - 1], 4);
            if ((i % 8u) == 0) {
                uint8_t t0 = temp[0];
                temp[0] = static_cast<uint8_t>(sbox(temp[1]) ^ rcon);
                temp[1] = sbox(temp[2]);
                temp[2] = sbox(temp[3]);
                temp[3] = sbox(t0);
                rcon = gfMul(rcon, 2);
            } else if ((i % 8u) == 4) {
                for (unsigned j = 0; j < 4; ++j) temp[j] = sbox(temp[j]);
            }
            for (unsigned j = 0; j < 4; ++j) w[i][j] = static_cast<uint8_t>(w[i - 8][j] ^ temp[j]);
        }
        for (unsigned r = 0; r < 15; ++r) {
            for (unsigned c = 0; c < 4; ++c) memcpy(roundKeys[r] + c * 4, w[r * 4 + c], 4);
        }
        wipeMemory(w, sizeof w);
    }

    ~Aes256() {
        wipeMemory(roundKeys, sizeof roundKeys);
    }

    void encryptBlock(const uint8_t in[16], uint8_t out[16]) const {
        uint8_t s[16];
        memcpy(s, in, 16);
        addRoundKey(s, roundKeys[0]);
        for (unsigned r = 1; r < 14; ++r) {
            for (unsigned i = 0; i < 16; ++i) s[i] = sbox(s[i]);
            shiftRows(s);
            mixColumns(s);
            addRoundKey(s, roundKeys[r]);
        }
        for (unsigned i = 0; i < 16; ++i) s[i] = sbox(s[i]);
        shiftRows(s);
        addRoundKey(s, roundKeys[14]);
        memcpy(out, s, 16);
        wipeMemory(s, sizeof s);
    }

    void decryptBlock(const uint8_t in[16], uint8_t out[16]) const {
        uint8_t s[16];
        memcpy(s, in, 16);
        addRoundKey(s, roundKeys[14]);
        for (unsigned r = 13; r >= 1; --r) {
            invShiftRows(s);
            for (unsigned i = 0; i < 16; ++i) s[i] = invSbox(s[i]);
            addRoundKey(s, roundKeys[r]);
            invMixColumns(s);
        }
        invShiftRows(s);
        for (unsigned i = 0; i < 16; ++i) s[i] = invSbox(s[i]);
        addRoundKey(s, roundKeys[0]);
        memcpy(out, s, 16);
        wipeMemory(s, sizeof s);
    }
};

// ---- RFC 3394 AES-256 Key Wrap / Unwrap ----------------------------------------------------

constexpr size_t kAesKwMaxBlocks = 64;  // up to 512 bytes plaintext

inline bool aes256KeyWrap(const uint8_t kek[32], const uint8_t *plain, size_t plainLen, uint8_t *out) {
    if (!kek || !plain || !out || (plainLen % 8u) != 0) return false;
    const size_t n = plainLen / 8u;
    if (n < 2u || n > kAesKwMaxBlocks) return false;

    uint8_t a[8];
    memset(a, 0xa6u, 8);
    uint8_t r[kAesKwMaxBlocks][8];
    for (size_t i = 0; i < n; ++i) memcpy(r[i], plain + i * 8u, 8);

    Aes256 aes(kek);
    uint8_t bIn[16], bOut[16];
    for (uint64_t j = 0; j < 6u; ++j) {
        for (size_t i = 0; i < n; ++i) {
            memcpy(bIn, a, 8);
            memcpy(bIn + 8, r[i], 8);
            aes.encryptBlock(bIn, bOut);
            const uint64_t t = n * j + (i + 1u);
            uint8_t tBe[8];
            storeBe64(tBe, t);
            for (unsigned k = 0; k < 8; ++k) a[k] = static_cast<uint8_t>(bOut[k] ^ tBe[k]);
            memcpy(r[i], bOut + 8, 8);
        }
    }
    memcpy(out, a, 8);
    for (size_t i = 0; i < n; ++i) memcpy(out + 8u + i * 8u, r[i], 8);
    wipeMemory(a, sizeof a);
    wipeMemory(r, sizeof r);
    wipeMemory(bIn, sizeof bIn);
    wipeMemory(bOut, sizeof bOut);
    return true;
}

inline bool aes256KeyUnwrap(const uint8_t kek[32], const uint8_t *wrapped, size_t wrappedLen, uint8_t *out) {
    if (!kek || !wrapped || !out || (wrappedLen % 8u) != 0) return false;
    if (wrappedLen < 24u) return false;
    const size_t n = (wrappedLen / 8u) - 1u;
    if (n > kAesKwMaxBlocks) return false;

    uint8_t a[8];
    memcpy(a, wrapped, 8);
    uint8_t r[kAesKwMaxBlocks][8];
    for (size_t i = 0; i < n; ++i) memcpy(r[i], wrapped + 8u + i * 8u, 8);

    Aes256 aes(kek);
    uint8_t bIn[16], bOut[16];
    for (int64_t j = 5; j >= 0; --j) {
        for (size_t idx = n; idx > 0; --idx) {
            const size_t i = idx - 1u;
            const uint64_t t = static_cast<uint64_t>(n) * static_cast<uint64_t>(j) + idx;
            uint8_t tBe[8];
            storeBe64(tBe, t);
            for (unsigned k = 0; k < 8; ++k) bIn[k] = static_cast<uint8_t>(a[k] ^ tBe[k]);
            memcpy(bIn + 8, r[i], 8);
            aes.decryptBlock(bIn, bOut);
            memcpy(a, bOut, 8);
            memcpy(r[i], bOut + 8, 8);
        }
    }
    uint8_t expectedIv[8];
    memset(expectedIv, 0xa6u, 8);
    const bool ok = ctEqual(a, expectedIv, 8);
    if (ok) {
        for (size_t i = 0; i < n; ++i) memcpy(out + i * 8u, r[i], 8);
    } else {
        wipeMemory(out, n * 8u);
    }
    wipeMemory(a, sizeof a);
    wipeMemory(r, sizeof r);
    wipeMemory(bIn, sizeof bIn);
    wipeMemory(bOut, sizeof bOut);
    return ok;
}

// ---- BLAKE2b (RFC 7693) --------------------------------------------------------------------

class Blake2b {
    uint64_t h[8] = {};
    uint64_t t0 = 0, t1 = 0;
    uint8_t buf[128] = {};
    size_t bufLen = 0;
    size_t outLen = 64;

    static void g(uint64_t v[16], unsigned a, unsigned b, unsigned c, unsigned d, uint64_t x, uint64_t y) {
        v[a] = v[a] + v[b] + x;
        v[d] = rotr64(v[d] ^ v[a], 32);
        v[c] = v[c] + v[d];
        v[b] = rotr64(v[b] ^ v[c], 24);
        v[a] = v[a] + v[b] + y;
        v[d] = rotr64(v[d] ^ v[a], 16);
        v[c] = v[c] + v[d];
        v[b] = rotr64(v[b] ^ v[c], 63);
    }

    void compress(const uint8_t block[128], bool isLast) {
        static const uint64_t iv[8] = {
            0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
            0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
        };
        static const uint8_t sigma[12][16] = {
            {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
            {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
            {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4},
            {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
            {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13},
            {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
            {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11},
            {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
            {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5},
            {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0},
            {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
            {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
        };
        uint64_t m[16], v[16];
        for (unsigned i = 0; i < 16; ++i) m[i] = loadLe64(block + i * 8);
        for (unsigned i = 0; i < 8; ++i) {
            v[i] = h[i];
            v[i + 8] = iv[i];
        }
        v[12] ^= t0;
        v[13] ^= t1;
        if (isLast) v[14] = ~v[14];
        for (unsigned r = 0; r < 12; ++r) {
            const uint8_t *s = sigma[r];
            g(v, 0, 4, 8, 12, m[s[0]], m[s[1]]);
            g(v, 1, 5, 9, 13, m[s[2]], m[s[3]]);
            g(v, 2, 6, 10, 14, m[s[4]], m[s[5]]);
            g(v, 3, 7, 11, 15, m[s[6]], m[s[7]]);
            g(v, 0, 5, 10, 15, m[s[8]], m[s[9]]);
            g(v, 1, 6, 11, 12, m[s[10]], m[s[11]]);
            g(v, 2, 7, 8, 13, m[s[12]], m[s[13]]);
            g(v, 3, 4, 9, 14, m[s[14]], m[s[15]]);
        }
        for (unsigned i = 0; i < 8; ++i) h[i] ^= v[i] ^ v[i + 8];
        wipeMemory(m, sizeof m);
        wipeMemory(v, sizeof v);
    }

    void addCounter(uint64_t inc) {
        t0 += inc;
        if (t0 < inc) ++t1;
    }

public:
    explicit Blake2b(size_t digestLen = 64) : outLen(digestLen) {
        static const uint64_t iv[8] = {
            0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
            0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
        };
        if (outLen == 0 || outLen > 64) outLen = 64;
        for (unsigned i = 0; i < 8; ++i) h[i] = iv[i];
        h[0] ^= 0x01010000ULL ^ static_cast<uint64_t>(outLen);
    }

    ~Blake2b() {
        wipeMemory(h, sizeof h);
        wipeMemory(buf, sizeof buf);
    }

    void update(const void *data, size_t n) {
        if (!data || !n) return;
        const uint8_t *p = static_cast<const uint8_t *>(data);
        while (n) {
            if (bufLen == 128) {
                addCounter(128);
                compress(buf, false);
                bufLen = 0;
            }
            size_t take = (128u - bufLen < n) ? (128u - bufLen) : n;
            memcpy(buf + bufLen, p, take);
            bufLen += take;
            p += take;
            n -= take;
        }
    }

    void updateLe32(uint32_t v) {
        uint8_t b[4];
        storeLe32(b, v);
        update(b, 4);
    }

    void final(uint8_t *out) {
        addCounter(bufLen);
        memset(buf + bufLen, 0, 128u - bufLen);
        compress(buf, true);
        uint8_t full[64];
        for (unsigned i = 0; i < 8; ++i) storeLe64(full + i * 8, h[i]);
        memcpy(out, full, outLen);
        wipeMemory(full, sizeof full);
    }
};

inline void blake2b(const uint8_t *data, size_t len, uint8_t *out, size_t outLen) {
    Blake2b ctx(outLen);
    if (data && len) ctx.update(data, len);
    ctx.final(out);
}

// ---- Argon2id v1.3 single-lane (RFC 9106, pure integer, caller-supplied scratch) -----------

constexpr uint32_t kArgon2DefaultMemKiB = 16384u;  // 16 MiB
constexpr uint32_t kArgon2MaxMemKiB = 32768u;      // 32 MiB ceiling
constexpr uint32_t kArgon2DefaultPasses = 2u;
constexpr uint32_t kArgon2BlockBytes = 1024u;
constexpr uint32_t kArgon2BlockWords = 128u;
constexpr uint32_t kArgon2SyncPoints = 4u;
constexpr uint32_t kArgon2Version = 0x13u;
constexpr uint32_t kArgon2TypeId = 2u;

inline void argon2Blake2bLong(const uint8_t *in, size_t inLen, uint8_t *out, uint32_t outLen) {
    uint8_t lenLe[4];
    storeLe32(lenLe, outLen);
    if (outLen <= 64u) {
        Blake2b ctx(outLen);
        ctx.update(lenLe, 4);
        if (in && inLen) ctx.update(in, inLen);
        ctx.final(out);
        return;
    }
    uint8_t v[64];
    {
        Blake2b ctx(64);
        ctx.update(lenLe, 4);
        if (in && inLen) ctx.update(in, inLen);
        ctx.final(v);
    }
    memcpy(out, v, 32);
    uint32_t pos = 32;
    while (outLen - pos > 64u) {
        uint8_t next[64];
        blake2b(v, 64, next, 64);
        memcpy(v, next, 64);
        memcpy(out + pos, v, 32);
        pos += 32;
    }
    blake2b(v, 64, out + pos, outLen - pos);
    wipeMemory(v, sizeof v);
}

inline void argon2GB(uint64_t &a, uint64_t &b, uint64_t &c, uint64_t &d) {
    auto fBlaMka = [](uint64_t x, uint64_t y) -> uint64_t {
        const uint64_t xl = x & 0xffffffffULL;
        const uint64_t yl = y & 0xffffffffULL;
        return x + y + 2ULL * (xl * yl);
    };
    a = fBlaMka(a, b);
    d = rotr64(d ^ a, 32);
    c = fBlaMka(c, d);
    b = rotr64(b ^ c, 24);
    a = fBlaMka(a, b);
    d = rotr64(d ^ a, 16);
    c = fBlaMka(c, d);
    b = rotr64(b ^ c, 63);
}

inline void argon2Permute16(uint64_t *v) {
    argon2GB(v[0], v[4], v[8], v[12]);
    argon2GB(v[1], v[5], v[9], v[13]);
    argon2GB(v[2], v[6], v[10], v[14]);
    argon2GB(v[3], v[7], v[11], v[15]);
    argon2GB(v[0], v[5], v[10], v[15]);
    argon2GB(v[1], v[6], v[11], v[12]);
    argon2GB(v[2], v[7], v[8], v[13]);
    argon2GB(v[3], v[4], v[9], v[14]);
}

inline void argon2FillBlock(const uint64_t *prev, const uint64_t *ref, uint64_t *next,
                            uint64_t *r, uint64_t *z, bool withXor) {
    for (uint32_t i = 0; i < kArgon2BlockWords; ++i) {
        r[i] = ref[i] ^ prev[i];
        z[i] = r[i];
    }
    // Rows of 16 uint64_t words.
    for (uint32_t row = 0; row < 8u; ++row) {
        argon2Permute16(z + row * 16u);
    }
    // Columns across 8 rows (2 uint64_t words per row slice).
    for (uint32_t col = 0; col < 8u; ++col) {
        uint64_t tmp[16];
        for (uint32_t row = 0; row < 8u; ++row) {
            tmp[row * 2u] = z[row * 16u + col * 2u];
            tmp[row * 2u + 1u] = z[row * 16u + col * 2u + 1u];
        }
        argon2Permute16(tmp);
        for (uint32_t row = 0; row < 8u; ++row) {
            z[row * 16u + col * 2u] = tmp[row * 2u];
            z[row * 16u + col * 2u + 1u] = tmp[row * 2u + 1u];
        }
    }
    if (withXor) {
        for (uint32_t i = 0; i < kArgon2BlockWords; ++i) next[i] ^= r[i] ^ z[i];
    } else {
        for (uint32_t i = 0; i < kArgon2BlockWords; ++i) next[i] = r[i] ^ z[i];
    }
    wipeMemory(r, kArgon2BlockBytes);
    wipeMemory(z, kArgon2BlockBytes);
}

inline void argon2NextAddresses(uint64_t *inputBlock,
                                uint64_t *addressBlock,
                                uint64_t *zeroBlock,
                                uint64_t *workR,
                                uint64_t *workZ) {
    memset(zeroBlock, 0, kArgon2BlockBytes);
    inputBlock[6] += 1u;
    argon2FillBlock(zeroBlock, inputBlock, addressBlock, workR, workZ, false);
    argon2FillBlock(zeroBlock, addressBlock, addressBlock, workR, workZ, false);
}

// Single-lane (p=1) Argon2id v1.3 matching RFC 9106.
// Caller supplies heap scratch buffer of at least argon2idScratchBytes(memKiB) bytes,
// which includes (memBlocks + 6) 1 KiB blocks so zero 1 KiB working blocks live on the
// kernel stack (prevents >4 KiB stack frames on arm64e XNU 16 KiB stacks).
constexpr uint32_t kArgon2WorkBlocks = 6u;

inline size_t argon2idScratchBytes(uint32_t memKiB) {
    if (memKiB < 8u) memKiB = 8u;
    if (memKiB > kArgon2MaxMemKiB) memKiB = kArgon2MaxMemKiB;
    const uint32_t memBlocks = (memKiB / kArgon2SyncPoints) * kArgon2SyncPoints;
    return static_cast<size_t>(memBlocks + kArgon2WorkBlocks) * kArgon2BlockBytes;
}

inline bool argon2id(const uint8_t *password, size_t passwordLen,
                     const uint8_t *salt, size_t saltLen,
                     uint32_t passes, uint32_t memKiB,
                     uint8_t *scratch, size_t scratchLen,
                     uint8_t *out, uint32_t outLen,
                     const uint8_t *secret = nullptr, size_t secretLen = 0,
                     const uint8_t *ad = nullptr, size_t adLen = 0) {
    if (!out || outLen < 4u || passes == 0u || memKiB < 8u || memKiB > kArgon2MaxMemKiB) return false;
    if (saltLen < 8u || !salt || (passwordLen && !password)) return false;
    if ((secretLen && !secret) || (adLen && !ad)) return false;
    if (passwordLen > 0xffffffffULL || saltLen > 0xffffffffULL ||
        secretLen > 0xffffffffULL || adLen > 0xffffffffULL) return false;

    const uint32_t segLen = memKiB / kArgon2SyncPoints;
    const uint32_t memBlocks = segLen * kArgon2SyncPoints;
    const size_t needed = static_cast<size_t>(memBlocks + kArgon2WorkBlocks) * kArgon2BlockBytes;
    if (!scratch || scratchLen < needed) return false;

    uint64_t *mem = reinterpret_cast<uint64_t *>(scratch);
    uint64_t *work = mem + static_cast<size_t>(memBlocks) * kArgon2BlockWords;
    uint8_t *blockRaw = reinterpret_cast<uint8_t *>(work + 0u * kArgon2BlockWords);
    uint64_t *inputBlock = work + 1u * kArgon2BlockWords;
    uint64_t *addressBlock = work + 2u * kArgon2BlockWords;
    uint64_t *zeroBlock = work + 3u * kArgon2BlockWords;
    uint64_t *workR = work + 4u * kArgon2BlockWords;
    uint64_t *workZ = work + 5u * kArgon2BlockWords;

    // H0 = BLAKE2b-64(p, T, m, t, v, y, |P|, P, |S|, S, |K|, K, |X|, X)
    uint8_t h0[72];
    {
        Blake2b ctx(64);
        ctx.updateLe32(1u);  // lanes p = 1
        ctx.updateLe32(outLen);
        ctx.updateLe32(memKiB);
        ctx.updateLe32(passes);
        ctx.updateLe32(kArgon2Version);
        ctx.updateLe32(kArgon2TypeId);
        ctx.updateLe32(static_cast<uint32_t>(passwordLen));
        if (passwordLen) ctx.update(password, passwordLen);
        ctx.updateLe32(static_cast<uint32_t>(saltLen));
        ctx.update(salt, saltLen);
        ctx.updateLe32(static_cast<uint32_t>(secretLen));
        if (secretLen) ctx.update(secret, secretLen);
        ctx.updateLe32(static_cast<uint32_t>(adLen));
        if (adLen) ctx.update(ad, adLen);
        ctx.final(h0);
    }

    // Initial two blocks B[0], B[1] for lane 0.
    storeLe32(h0 + 64, 0u);
    storeLe32(h0 + 68, 0u);
    argon2Blake2bLong(h0, 72, blockRaw, kArgon2BlockBytes);
    for (uint32_t i = 0; i < kArgon2BlockWords; ++i) mem[i] = loadLe64(blockRaw + i * 8u);

    storeLe32(h0 + 64, 1u);
    storeLe32(h0 + 68, 0u);
    argon2Blake2bLong(h0, 72, blockRaw, kArgon2BlockBytes);
    for (uint32_t i = 0; i < kArgon2BlockWords; ++i) {
        mem[kArgon2BlockWords + i] = loadLe64(blockRaw + i * 8u);
    }

    memset(inputBlock, 0, kArgon2BlockBytes);
    memset(addressBlock, 0, kArgon2BlockBytes);

    for (uint32_t pass = 0; pass < passes; ++pass) {
        for (uint32_t slice = 0; slice < kArgon2SyncPoints; ++slice) {
            const bool dataIndependent = (pass == 0u && slice < 2u);
            if (dataIndependent) {
                memset(inputBlock, 0, kArgon2BlockBytes);
                inputBlock[0] = pass;
                inputBlock[1] = 0u;  // lane 0
                inputBlock[2] = slice;
                inputBlock[3] = memBlocks;
                inputBlock[4] = passes;
                inputBlock[5] = kArgon2TypeId;
                inputBlock[6] = 0u;
                argon2NextAddresses(inputBlock, addressBlock, zeroBlock, workR, workZ);
            }
            const uint32_t startIdx = (pass == 0u && slice == 0u) ? 2u : 0u;
            for (uint32_t idx = startIdx; idx < segLen; ++idx) {
                const uint32_t cur = slice * segLen + idx;
                const uint32_t prev = (cur == 0u) ? (memBlocks - 1u) : (cur - 1u);
                uint64_t pseudoRand = 0;
                if (dataIndependent) {
                    const uint32_t addrIdx = idx % kArgon2BlockWords;
                    if (addrIdx == 0u && idx != 0u) {
                        argon2NextAddresses(inputBlock, addressBlock, zeroBlock, workR, workZ);
                    }
                    pseudoRand = addressBlock[addrIdx];
                } else {
                    pseudoRand = mem[static_cast<size_t>(prev) * kArgon2BlockWords];
                }
                const uint32_t j1 = static_cast<uint32_t>(pseudoRand & 0xffffffffULL);

                uint32_t refAreaSize = 0;
                uint32_t startPos = 0;
                if (pass == 0u) {
                    startPos = 0u;
                    if (slice == 0u) {
                        refAreaSize = idx - 1u;
                    } else {
                        refAreaSize = slice * segLen + idx - 1u;
                    }
                } else {
                    startPos = ((slice + 1u) % kArgon2SyncPoints) * segLen;
                    refAreaSize = (kArgon2SyncPoints - 1u) * segLen + idx - 1u;
                }
                uint64_t rel = static_cast<uint64_t>(j1);
                rel = (rel * rel) >> 32;
                rel = refAreaSize - 1u - ((static_cast<uint64_t>(refAreaSize) * rel) >> 32);
                const uint32_t refIdx = (startPos + static_cast<uint32_t>(rel)) % memBlocks;

                argon2FillBlock(mem + static_cast<size_t>(prev) * kArgon2BlockWords,
                                mem + static_cast<size_t>(refIdx) * kArgon2BlockWords,
                                mem + static_cast<size_t>(cur) * kArgon2BlockWords,
                                workR, workZ, pass != 0u);
            }
        }
    }

    // Final block C = B[memBlocks - 1] (single lane).
    const uint64_t *last = mem + static_cast<size_t>(memBlocks - 1u) * kArgon2BlockWords;
    for (uint32_t i = 0; i < kArgon2BlockWords; ++i) storeLe64(blockRaw + i * 8u, last[i]);
    argon2Blake2bLong(blockRaw, kArgon2BlockBytes, out, outLen);

    wipeMemory(h0, sizeof h0);
    wipeMemory(scratch, needed);
    return true;
}

}  // namespace unixnu::aks_crypto
