// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Scalar reference for the packed U8 x S8 tile used by the host tests.
static int model_tile(void *context, uint8_t *a, int8_t *b, uint8_t *planes) {
    (void)context;
    for (unsigned i = 0; i < 64; ++i)
        for (unsigned j = 0; j < 32; ++j) {
            int sum = 0;
            for (unsigned k = 0; k < 32; ++k)
                sum += a[index8(i, k)] * b[index8(k, j)];
            for (unsigned byte = 0; byte < 3; ++byte)
                planes[byte * 2048 + index8(i, j)] = (uint32_t)sum >> (8 * byte);
        }
    return 0;
}
