// SPDX-License-Identifier: BSD-2-Clause-Patent
// Public tensor types shared with the Metal driver. No device transport.
#pragma once
#include "muyu_dense3_abi.h"
#include <stddef.h>

typedef struct MuyuDense3Plan MuyuDense3Plan;
typedef struct {
    const uint16_t *matrix, *bias;
    size_t matrix_elements, bias_elements;
} MuyuDense3Layer;
