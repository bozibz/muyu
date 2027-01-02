// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include "../src/muyu_dense3_reference.h"
#include "../src/muyu_dense3_pack.h"

static uint16_t matrix[MuyuDense3Coefficients], bias[256];
static uint8_t bytes[MuyuDense3Coefficients / 2 + 1];

static void validate(const MuyuDense3Plan *p, unsigned bits) {
    memset(bytes, 0xa5, sizeof(bytes));
    unsigned used = dense3_compact_pack(bytes, p->packed);
    assert(used == bits * MuyuDense3Coefficients / 8);
    // Decode by layer, logical row and input channel, independently of
    // the four-byte source layout and vectorized receiver.
    unsigned offset = 0;
    for (unsigned layer = 0; layer < 3; ++layer) {
        unsigned rows = layer == 2 ? 128 : 256;
        for (unsigned j = 0; j < rows; ++j)
            for (unsigned k = 0; k < 256; ++k) {
                unsigned word = (offset + j / 32 * 32 * 256) * bits / 32 + (k / (32 / bits)) * 32 + j % 32;
                unsigned bit = (k * bits) % 32;
                int code = (bytes[4 * word + bit / 8] >> (bit % 8)) & ((1u << bits) - 1);
                int q = code * (bits == 2 ? 2 : 1) - 3;
                assert(q == p->logical[offset + j * 256 + k]);
            }
        offset += rows * 256;
    }
    for (unsigned i = used; i < sizeof(bytes); ++i)
        assert(bytes[i] == 0xa5);
}
int main(void) {
    for (int i = 0; i < 2401; ++i) {
        int t = i;
        int8_t q[4];
        unsigned expected = 0;
        for (unsigned k = 0; k < 4; k++) {
            q[k] = t % 7 - 3;
            expected |= (t % 7) << (4 * k);
            t /= 7;
        }
        assert(compact_code4(q, 0) == expected);
    }
    for (int i = 0; i < 256; ++i) {
        int8_t q[4];
        for (unsigned k = 0; k < 4; k++)
            q[k] = 2 * ((i >> (2 * k)) & 3) - 3;
        assert(compact_code4(q, 1) == (unsigned)i);
    }
    const uint16_t code[] = {0xae00, 0xac00, 0xa800, 0, 0x2800, 0x2c00, 0x2e00};
    MuyuDense3Layer layers[3] = {
        {matrix, bias, 65536, 256}, {matrix + 65536, bias, 65536, 256}, {matrix + 131072, bias, 32768, 128}};
    uint32_t state = 373737;
    for (unsigned pass = 0; pass < 3; ++pass) {
        for (unsigned i = 0; i < MuyuDense3Coefficients; ++i) {
            state = state * 1664525u + 1013904223u;
            matrix[i] = code[pass == 2 ? (state >> 7) % 7 : (state >> 30) * 2];
        }
        if (pass == 1) matrix[MuyuDense3Coefficients - 1] = 0x2c00;
        MuyuDense3Plan *p = dense3_prepare(layers);
        assert(p);
        validate(p, pass ? 4 : 2);
        free(p);
    }
    puts("[PASS] 2657 coefficient combinations and 491520 logical weights, including final even outlier");
}
