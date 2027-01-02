// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <unistd.h>
static inline void IODelay(unsigned us) { usleep(us); }
