// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ordered half-precision multiply-adds. In general the inner dimension
// cannot be reduced across a rounding boundary. Split the magnitude m
// into low + 16*high. HMX computes (low, high) dot (q, 16*q) for every
// row and column. The signed product fits in 16 bits (2047 * 3).
static int dense3(u8 *mem, const u16 *input, const s8 *weights, u32 *counts) {
    for (unsigned i = 0; i < MuyuDense3Coefficients; ++i)
        if (weights[i] < -3 || weights[i] > 3) return -21;
    s8 *right = (s8 *)(mem + 2048);
    for (unsigned layer = 0; layer < 3; ++layer) {
        unsigned n = layer == 2 ? 128 : 256;
        u16 *out = (u16 *)(mem + 65536 + 32768 * (layer & 1));
        counts[layer] = 0;
        u64 used = 0;
        for (unsigned i = 0; i < MuyuDense3Inputs; ++i) {
            if ((input[i] & 0x7c00) == 0x7c00) return -22;
            used |= units(input[i]);
        }
        // For a single power of two and zero all prefixes are exact:
        // |sum| <= 768 units, each at least 2^-24 and at most 2^6.
        // Reduce 16 signed lanes per HMX tile only under this certificate.
        if (!used) used = 32;
        unsigned step = !(used & (used - 1)) && used >= 32 && used <= (1ull << 35) ? 16 : 1;
        if (step == 1)
            for (unsigned i = 0; i < 3072; ++i)
                mem[i] = 0;
        for (unsigned base = 0; base < 256; base += step) {
            i64 *scale = (i64 *)(mem + 12288);
            for (unsigned i = 0; i < 64; ++i) {
                const u16 *row = input + i * 256 + base;
                if (step == 1) {
                    unsigned v = *row, e = (v >> 10) & 31;
                    unsigned m = (v & 1023) + (e ? 1024 : 0);
                    mem[pos8(i, 0)] = m & 15;
                    mem[pos8(i, 1)] = m >> 4;
                    i64 factor = 1ll << (e ? e - 1 : 0);
                    scale[i] = v >> 15 ? -factor : factor;
                } else {
                    scale[i] = used;
                    for (unsigned k = 0; k < 16; ++k) {
                        unsigned v = row[k];
                        mem[pos8(i, k * 2)] = v != 0 && v < 0x8000;
                        mem[pos8(i, k * 2 + 1)] = v > 0x8000;
                    }
                }
            }
            for (unsigned col = 0; col < n; col += 32) {
                const s8 *w = weights + col * 256 + (base / 32) * 1024;
                for (unsigned k = 0; k < step; ++k)
                    for (unsigned j = 0; j < 32; ++j) {
                        int q = w[pos8((base + k) & 31, j)];
                        right[pos8(k * 2, j)] = q;
                        right[pos8(k * 2 + 1, j)] = step == 1 ? 16 * q : -q;
                    }
                if (product(mem)) return -23;
                ++counts[layer];
                for (unsigned i = 0; i < 64; ++i)
                    for (unsigned j = 0; j < 32; ++j) {
                        unsigned p = pos8(i, j);
                        int word = mem[8192 + p] + 256 * mem[4096 + p];
                        int dot = word - (word >= 32768 ? 65536 : 0);
                        u16 *dst = out + i * n + col + j;
                        u16 prev = base ? *dst : 0;
                        i64 acc = units(prev) << 5;
                        i64 value = (prev >> 15 ? -acc : acc) + dot * scale[i];
                        u16 v = round_q29(value);
                        if ((v & 0x7c00) == 0x7c00) return -24;
                        // The zero bias is added after the ordered reduction.
                        // -0 + +0 rounds to +0 even on the final linear layer.
                        // Within the reduction the sign of exact zero cannot
                        // affect any later nonzero sum.
                        if (base + step == 256 && (v == 0x8000 || (layer != 2 && (v & 0x8000)))) v = 0;
                        *dst = v;
                    }
            }
        }
        input = out;
        weights += n * 256;
    }
    return 0;
}
