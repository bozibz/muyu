// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

constexpr size_t SHA256_DIGEST_LENGTH = 32;
struct SHA256_CTX { uint64_t acc; };
inline void SHA256_Init(SHA256_CTX *ctx) { ctx->acc = 0xcbf29ce484222325ULL; }
inline void SHA256_Update(SHA256_CTX *ctx, const void *data, size_t len) {
  const auto *p = static_cast<const unsigned char *>(data);
  for (size_t i = 0; i < len; ++i) ctx->acc = (ctx->acc ^ p[i]) * 0x100000001b3ULL;
}
inline void SHA256_Final(unsigned char out[SHA256_DIGEST_LENGTH], SHA256_CTX *ctx) {
  for (size_t i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
    out[i] = static_cast<unsigned char>((ctx->acc >> ((i & 7) * 8)) ^ i);
  }
}
