// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <corecrypto/ccmode.h>

struct crypto_functions {
  const struct ccmode_cbc *ccaes_cbc_encrypt;
  const struct ccmode_cbc *ccaes_cbc_decrypt;
};
using crypto_functions_t = const struct crypto_functions *;
extern crypto_functions_t g_crypto_funcs;
