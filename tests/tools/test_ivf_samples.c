// SPDX-License-Identifier: BSD-2-Clause-Patent
// Independent of ffmpeg or Darwin. Exercise every byte in one sparse frame.
#include "../../tools/lab/bench/IVFSamples.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    uint8_t *ref = calloc(MUYU_IVF_REFERENCE, 1);
    const size_t ys = 4096, uvs = 3968, yBytes = ys*2160, uvBytes = uvs*1080;
    uint8_t *y = calloc(yBytes, 1), *uv = malloc(uvBytes);
    assert(ref && y && uv);
    memcpy(ref, "MUYUIVF1VP90", 12);
    const uint8_t geometry[] = {0,15,112,8,120,0,30,0,20,0,12,0};
    memcpy(ref+12, geometry, sizeof(geometry));
    uint8_t digest[32] = {0};
    assert(muyu_ivf_header(ref, MUYU_IVF_REFERENCE, "VP90", digest));
    assert(!muyu_ivf_header(ref, MUYU_IVF_REFERENCE-1, "VP90", digest));
    assert(!muyu_ivf_header(ref, MUYU_IVF_REFERENCE, "AV01", digest));
    digest[1] = 1;
    assert(!muyu_ivf_header(ref, MUYU_IVF_REFERENCE, "VP90", digest));
    for (int frame = 0; frame < 120; ++frame) {
        uint8_t *p = ref + MUYU_IVF_HEADER + frame*MUYU_IVF_BYTES;
        for (int i = 0; i < 240; ++i, p += 6) {
            memset(p, frame, 4);
            p[4] = (uint8_t)(1 + frame);
            p[5] = (uint8_t)(245 - frame);
        }
    }
    for (size_t i = 0; i < uvBytes; i += 2) { uv[i] = 1; uv[i+1] = 245; }
    MuyuIVFObservation ok = muyu_ivf_compare(ref, MUYU_IVF_REFERENCE, 120, true, y, ys, yBytes, uv, uvs, uvBytes);
    assert(ok.seen && ok.readable && ok.ptsOK && ok.phase == 0 && !ok.swapped);
    assert(!muyu_ivf_compare(ref, 20, 0, true, y, ys, yBytes, uv, uvs, uvBytes).readable);
    assert(!muyu_ivf_compare(ref, MUYU_IVF_REFERENCE, 0, true, y, SIZE_MAX, yBytes, uv, uvs, uvBytes).readable);
    assert(!muyu_ivf_compare(ref, MUYU_IVF_REFERENCE, 0, true, y, ys, yBytes, uv, 3839, uvBytes).readable);
    assert(!muyu_ivf_compare(ref, MUYU_IVF_REFERENCE, 0, true, y, ys, yBytes, uv, uvs, 15).readable);
    // Grid centres are 192x180 apart in the luma plane. Single-bit errors
    // must fail at each Y coordinate and each independent chroma channel.
    for (size_t r = 90; r < 2160; r += 180) {
        for (size_t x = 96; x < 3840; x += 192) {
            uint8_t *a = y + r*ys + x, *b = uv + r/2*uvs + x;
            uint8_t *bytes[] = {a, a+1, a+ys, a+ys+1, b, b+1};
            for (int k = 0; k < 6; ++k) {
                *bytes[k] ^= 1;
                MuyuIVFObservation v = muyu_ivf_compare(ref, MUYU_IVF_REFERENCE, 0, true, y, ys, yBytes, uv, uvs, uvBytes);
                assert(v.readable && v.phase == -1 && v.badY == (k < 4) && v.badCb == (k == 4) && v.badCr == (k == 5));
                *bytes[k] ^= 1;
            }
        }
    }
    MuyuIVFObservation outputs[360];
    for (int i = 0; i < 360; ++i) {
        outputs[i] = ok;
        outputs[i].phase = (int16_t)(i%120);
    }
    assert(!muyu_ivf_stats(outputs, 120).passed && !muyu_ivf_stats(outputs, 241).passed);
    MuyuIVFStats all = muyu_ivf_stats(outputs, 360);
    assert(all.passed && all.boundaries == 2 && all.matched == 360 && all.firstBad == -1);
    outputs[120].readable = false;
    outputs[170].ptsOK = false;
    outputs[239].seen = false;
    MuyuIVFStats bad = muyu_ivf_stats(outputs, 360);
    assert(!bad.passed && bad.firstBad == 120 && bad.boundaries == 0 && bad.matched == 357);
    assert(bad.missing == 1 && bad.readErrors == 1 && bad.ptsErrors == 1);
    free(ref); free(y); free(uv);
    puts("IVF: 1440 one-bit faults, padded planes, bounds, phase, timing and full-loop gates passed");
}
