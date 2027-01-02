// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../../tools/lab/bench/Main10Samples.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    enum { width = 318, height = 272, stride = 768 };
    uint8_t bytes[height * stride];
    assert(!muyu_main10_samples(NULL, width, height, stride, 1).count);
    assert(!muyu_main10_samples(bytes, width, height, 0, 1).count);
    assert(!muyu_main10_samples(bytes, width, height, width * 2 - 1, 1).count);
    assert(!muyu_main10_samples(bytes, width, 0, stride, 1).count);
    assert(!muyu_main10_chroma(NULL, width/2, height/2, stride, 0).cb.count);
    assert(!muyu_main10_chroma(bytes, width/2, height/2, 0, 0).cb.count);
    assert(!muyu_main10_chroma(bytes, width/2, height/2, width*2-1, 0).cr.count);
    assert(!muyu_main10_chroma(bytes, 1, 2, SIZE_MAX, 0).cr.count);
    for (uint32_t frame = 0; frame < 72; ++frame) {
        memset(bytes, 0xff, sizeof bytes);
        for (size_t y = 0; y < height; ++y) {
            unsigned v = 64 + (unsigned)((y * 3 + ((frame * 29) & 0x1ff)) % 876);
            size_t bar = (frame * 97u + y) % (width - 64u);
            for (size_t x = 0; x < width; ++x) {
                uint16_t pixel = (uint16_t)((x >= bar && x < bar + 64 ? v ^ 0x155u : v) << 6);
                memcpy(bytes + y * stride + x * 2, &pixel, sizeof pixel);
            }
        }
        MuyuMain10Samples exact = muyu_main10_samples(bytes, width, height, stride, frame);
        assert(exact.count == 512 && exact.error == 0 && exact.low_bits);
        assert(muyu_main10_in_phase(exact, frame));
        assert(!muyu_main10_in_phase(muyu_main10_samples(bytes, width, height, stride, frame + 1), frame + 1));
        if (frame)
            assert(!muyu_main10_in_phase(muyu_main10_samples(bytes, width, height, stride, frame - 1), frame - 1));
        for (size_t k = 0; k < sizeof bytes; k += 2) bytes[k] &= 0x3f;
        MuyuMain10Samples padded = muyu_main10_samples(bytes, width, height, stride, frame);
        assert(!padded.low_bits && padded.error > 0 && muyu_main10_in_phase(padded, frame));
        for (unsigned variant = 0; variant < 3; ++variant) {
            memset(bytes, 0xff, sizeof bytes);
            for (size_t y = 0; y < height / 2; ++y) {
                unsigned u = 256 + ((y + frame * 13) & 511u), v = 768 - ((y + frame * 11) & 511u);
                if (variant == 2) { u &= ~3u; v &= ~3u; }
                uint16_t uv[2] = {(uint16_t)((variant == 1 ? v : u) << 6),
                                  (uint16_t)((variant == 1 ? u : v) << 6)};
                for (size_t x = 0; x < width/2; ++x) memcpy(bytes + y * stride + x * 4, uv, sizeof uv);
            }
            MuyuMain10Chroma c = muyu_main10_chroma(bytes, width/2, height/2, stride, frame);
            assert(c.cb.count == 176 && c.cr.count == c.cb.count);
            if (variant == 0) {
                assert(!c.cb.error && !c.cr.error && c.cb.low_bits && c.cr.low_bits);
                assert(muyu_chroma_in_phase(c, frame));
                c = muyu_main10_chroma(bytes, width/2, height/2, stride, frame + 1);
                assert(!muyu_chroma_in_phase(c, frame + 1));
            } else if (variant == 1) {
                assert(!c.swapped_error && !muyu_chroma_in_phase(c, frame));
            } else {
                assert(!c.cb.low_bits && !c.cr.low_bits && c.cb.error && c.cr.error);
            }
        }
    }
    puts("P010: 72 matched frames, stale, swapped UV and 8-bit padding checks passed");
    return 0;
}
