// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

inline void cc_clear(size_t n, void *p) {
  if (p && n) std::memset(p, 0, n);
}
