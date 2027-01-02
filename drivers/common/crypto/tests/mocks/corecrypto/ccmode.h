// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

struct cccbc_ctx { unsigned char b[1]; };
struct cccbc_iv { unsigned char b[16]; };

struct ccmode_cbc {
  size_t size;
  size_t block_size;
  int (*init)(const struct ccmode_cbc *cbc, cccbc_ctx *ctx, size_t key_len, const void *key);
  int (*cbc)(const cccbc_ctx *ctx, cccbc_iv *iv, size_t nblocks, const void *in, void *out);
  const void *custom;
};

inline int cccbc_set_iv(const struct ccmode_cbc *mode, cccbc_iv *iv, const void *data) {
  if (!mode || !iv || mode->block_size != 16) return -1;
  if (data) std::memcpy(iv->b, data, 16);
  else std::memset(iv->b, 0, 16);
  return 0;
}

inline int cccbc_init(const struct ccmode_cbc *mode, cccbc_ctx *ctx,
                      size_t key_len, const void *key) {
  return mode->init(mode, ctx, key_len, key);
}

inline int cccbc_update(const struct ccmode_cbc *mode, cccbc_ctx *ctx,
                        cccbc_iv *iv, size_t nblocks, const void *in, void *out) {
  return mode->cbc(ctx, iv, nblocks, in, out);
}
