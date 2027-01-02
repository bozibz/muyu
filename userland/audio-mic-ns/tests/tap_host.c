/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host unit tests for the PTAP v3 read-only microphone tap ABI (AudioTap.h).
 * Verifies header layout/offsets, ring wraparound for mono/stereo/quad layouts,
 * overwrite rejection, buffer capacity bounds, and ARM64 seqlock odd/even
 * layout transition rejection.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "AudioTap.h"

static unsigned g_checks;
#define EXPECT(expr)                                                               \
    do {                                                                           \
        ++g_checks;                                                                \
        if (!(expr)) {                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);        \
            exit(1);                                                               \
        }                                                                          \
    } while (0)

static uint8_t g_tap_buf[PIANO_TAP_BYTES] __attribute__((aligned(16)));

int main(void)
{
    EXPECT(offsetof(PianoTapHeader, magic) == 0u);
    EXPECT(offsetof(PianoTapHeader, version) == 4u);
    EXPECT(offsetof(PianoTapHeader, frames) == 8u);
    EXPECT(offsetof(PianoTapHeader, rate) == 12u);
    EXPECT(offsetof(PianoTapHeader, written) == 16u);
    EXPECT(offsetof(PianoTapHeader, run) == 24u);
    EXPECT(offsetof(PianoTapHeader, gain_q15) == 28u);
    EXPECT(offsetof(PianoTapHeader, muted) == 32u);
    EXPECT(offsetof(PianoTapHeader, write_ms) == 36u);
    EXPECT(offsetof(PianoTapHeader, clients) == 40u);
    EXPECT(offsetof(PianoTapHeader, opens) == 44u);
    EXPECT(offsetof(PianoTapHeader, refused) == 48u);
    EXPECT(offsetof(PianoTapHeader, periods) == 52u);
    EXPECT(offsetof(PianoTapHeader, channels) == 56u);
    EXPECT(offsetof(PianoTapHeader, layout_gen) == 60u);
    EXPECT(PIANO_TAP_BYTES == PIANO_TAP_HEADER_BYTES + 4u * PIANO_TAP_FRAMES * 2u);
    EXPECT((PIANO_TAP_FRAMES & PIANO_TAP_MASK) == 0u);

    PianoTapHeader *hdr = (PianoTapHeader *)(void *)g_tap_buf;
    memset(g_tap_buf, 0x5a, sizeof(g_tap_buf));
    audio_tap_init(hdr);
    EXPECT(hdr->magic == PIANO_TAP_MAGIC && hdr->version == PIANO_TAP_VERSION);
    EXPECT(hdr->frames == PIANO_TAP_FRAMES && hdr->rate == PIANO_TAP_RATE);
    EXPECT(hdr->gain_q15 == 32767u && audio_tap_written(hdr) == 0u);
    EXPECT(audio_tap_channels(hdr) == 0u && hdr->layout_gen == 0u);

    int16_t mono[480], stereo[960], quad[1920], out[8192];
    const uint32_t out_cap = (uint32_t)(sizeof(out) / sizeof(out[0]));

    /* Mono writes and reads across > 2 full ring wraps. */
    uint64_t rd = 0u, seq = 0u;
    for (uint32_t p = 0u; p < 80u; ++p) {
        for (uint32_t i = 0u; i < 480u; ++i) mono[i] = (int16_t)((p * 480u + i) & 0x7fffu);
        audio_tap_write(hdr, mono, 480u, 12345u, 0, p * 10u);
        if (p % 3u == 2u) {
            const uint64_t wr = audio_tap_written(hdr);
            const uint32_t n = (uint32_t)(wr - rd);
            EXPECT(audio_tap_read(hdr, rd, out, n, 1u, out_cap));
            for (uint32_t i = 0u; i < n; ++i, ++seq)
                EXPECT(out[i] == (int16_t)(seq & 0x7fffu));
            rd = wr;
        }
    }
    EXPECT(audio_tap_channels(hdr) == 1u);
    EXPECT((__atomic_load_n(&hdr->layout_gen, __ATOMIC_ACQUIRE) & 1u) == 0u);
    EXPECT(hdr->periods == 80u && hdr->gain_q15 == 12345u && hdr->muted == 0u);

    /* Overwrite boundary: exact ring depth ok, one frame older rejected. */
    const uint64_t wr_now = audio_tap_written(hdr);
    EXPECT(audio_tap_read(hdr, wr_now - PIANO_TAP_FRAMES, out, 32u, 1u, out_cap));
    EXPECT(!audio_tap_read(hdr, wr_now - PIANO_TAP_FRAMES - 1u, out, 32u, 1u, out_cap));

    /* Stereo writes/reads across wrap and layout generation bump. */
    const uint32_t gen_mono = __atomic_load_n(&hdr->layout_gen, __ATOMIC_ACQUIRE);
    uint64_t s_rd = wr_now, s_val = 0u;
    for (uint32_t p = 0u; p < 72u; ++p) {
        for (uint32_t i = 0u; i < 480u; ++i) {
            const int16_t v = (int16_t)((s_val++ & 0x3fffu) + 1u);
            stereo[2u * i] = v;
            stereo[2u * i + 1u] = (int16_t)(-v);
        }
        audio_tap_write2(hdr, stereo, 480u, 32767u, 0, p * 10u);
        if (p % 2u == 1u) {
            const uint64_t wr = audio_tap_written(hdr);
            const uint32_t n = (uint32_t)(wr - s_rd);
            EXPECT(audio_tap_read(hdr, s_rd, out, n, 2u, out_cap));
            const uint64_t start_v = s_val - n;
            for (uint32_t i = 0u; i < n; ++i) {
                const int16_t v = (int16_t)(((start_v + i) & 0x3fffu) + 1u);
                EXPECT(out[2u * i] == v && out[2u * i + 1u] == (int16_t)(-v));
            }
            s_rd = wr;
        }
    }
    EXPECT(audio_tap_channels(hdr) == 2u);
    const uint32_t gen_stereo = __atomic_load_n(&hdr->layout_gen, __ATOMIC_ACQUIRE);
    EXPECT(gen_stereo == gen_mono + 2u);

    /* Quad writes/reads across wrap. */
    uint64_t q_rd = audio_tap_written(hdr), q_val = 0u;
    for (uint32_t p = 0u; p < 70u; ++p) {
        for (uint32_t i = 0u; i < 480u; ++i) {
            const int16_t v = (int16_t)((q_val++ & 0x1fffu) + 10u);
            quad[4u * i] = v;
            quad[4u * i + 1u] = (int16_t)(v + 1);
            quad[4u * i + 2u] = (int16_t)(-v);
            quad[4u * i + 3u] = (int16_t)(-(v + 1));
        }
        audio_tap_write4(hdr, quad, 480u, 30000u, 0, p * 10u);
        if (p % 2u == 1u) {
            const uint64_t wr = audio_tap_written(hdr);
            const uint32_t n = (uint32_t)(wr - q_rd);
            EXPECT(audio_tap_read(hdr, q_rd, out, n, 4u, out_cap));
            const uint64_t start_v = q_val - n;
            for (uint32_t i = 0u; i < n; ++i) {
                const int16_t v = (int16_t)(((start_v + i) & 0x1fffu) + 10u);
                EXPECT(out[4u * i] == v && out[4u * i + 1u] == (int16_t)(v + 1));
                EXPECT(out[4u * i + 2u] == (int16_t)(-v) && out[4u * i + 3u] == (int16_t)(-(v + 1)));
            }
            q_rd = wr;
        }
    }
    EXPECT(audio_tap_channels(hdr) == 4u);
    EXPECT(__atomic_load_n(&hdr->layout_gen, __ATOMIC_ACQUIRE) == gen_stereo + 2u);

    /* Bounds, invalid layout, and odd seqlock generation rejection. */
    int16_t small[1024];
    memset(small, 0x33, sizeof(small));
    EXPECT(!audio_tap_read(NULL, 0u, small, 1u, 4u, 1024u));
    EXPECT(!audio_tap_read(hdr, 0u, NULL, 1u, 4u, 1024u));
    EXPECT(!audio_tap_read(hdr, q_rd - 256u, small, 256u, 3u, 1024u));
    EXPECT(!audio_tap_read(hdr, q_rd - 257u, small, 257u, 4u, 1024u));
    EXPECT(!audio_tap_read(hdr, q_rd - 256u, small, 256u, 2u, 1024u));
    EXPECT(small[0] == 0x3333 && small[1023] == 0x3333);

    const uint32_t gen_ok = __atomic_load_n(&hdr->layout_gen, __ATOMIC_ACQUIRE);
    __atomic_store_n(&hdr->layout_gen, gen_ok + 1u, __ATOMIC_RELEASE);
    EXPECT(!audio_tap_read(hdr, q_rd - 64u, small, 64u, 4u, 1024u));
    __atomic_store_n(&hdr->layout_gen, gen_ok, __ATOMIC_RELEASE);
    EXPECT(audio_tap_read(hdr, q_rd - 64u, small, 64u, 4u, 1024u));

    /* The reader need not observe the muted period for it to be erased. */
    for (unsigned ch = 1; ch <= 4; ch *= 2) {
        for (int zero = 0; zero < 2; ++zero) {
            audio_tap_init(hdr);
            audio_tap_commit_samples(hdr, quad, 480, ch, 32767, 0, 1);
            const uint32_t epoch = hdr->run;
            audio_tap_commit_samples(hdr, quad, 480, ch, zero ? 0 : 32767, !zero, 2);
            EXPECT(hdr->run == epoch + 1 && audio_tap_written(hdr) == 960);
            for (uint32_t j = 0; j <= PIANO_TAP_SAMPLE_MASK; ++j)
                EXPECT(!audio_tap_ring_ro(hdr)[j]);
            audio_tap_commit_samples(hdr, quad, 480, ch, zero ? 0 : 32767, !zero, 3);
            EXPECT(hdr->run == epoch + 1);
            audio_tap_control(hdr, 32767, 0);
            EXPECT(hdr->run == epoch + 2 && !hdr->muted);
            EXPECT(audio_tap_read(hdr, 0, out, 1440, ch, out_cap));
            for (unsigned j = 0; j < ch * 1440; ++j) EXPECT(out[j] == 0);
            audio_tap_commit_samples(hdr, quad, 480, ch, 30000, 0, 4);
            EXPECT(audio_tap_read(hdr, 1440, out, 480, ch, out_cap));
            EXPECT(!memcmp(out, quad, ch * 480 * sizeof(int16_t)));
            audio_tap_discard(hdr);
            EXPECT(hdr->run == epoch + 3 && audio_tap_written(hdr) == 1920);
            EXPECT(!audio_tap_ring_ro(hdr)[1440*ch]);
        }
    }
    printf("PASS tap: %u checks\n", g_checks);
    return 0;
}
