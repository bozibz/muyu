/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * ASan/UBSan host tests for MicNsCore (RNNoise + dual-mic spatial Wiener core):
 *   - Bypass passthrough integrity and single-sample slip tracking under +-200 ppm drift
 *   - Pink-noise suppression (>= 20 dB) and exact silence preservation
 *   - Dual-mic coherent/aligned speech passthrough, diffuse noise extra suppression,
 *     dead-mic single-channel fallback, and 999 Hz positive-peak alignment stability
 *   - Mid-stream mono/stereo/quad layout switches with full pending batches
 *   - Full-scale INT16_MIN/INT16_MAX and opposite-polarity zero-NaN/[-1,1] bounds
 *   - Capture session reset, underrun, reader stall, mute, and Q15 gain events
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "MicNsCore.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static unsigned g_checks;
#define EXPECT(expr)                                                               \
    do {                                                                           \
        ++g_checks;                                                                \
        if (!(expr)) {                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);        \
            exit(1);                                                               \
        }                                                                          \
    } while (0)

static uint8_t g_tap_mem[PIANO_TAP_BYTES] __attribute__((aligned(16)));
static PianoTapHeader *g_tap;
static MicNs g_core;
static uint64_t g_now_us;

static uint64_t host_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint32_t lcg_next(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return (*state >> 16) & 0x7fffu;
}

typedef int16_t (*SampleFn)(uint64_t idx);

typedef struct {
    double ppm;
    double next_us;
    uint32_t queued;
    uint32_t batch;
    uint64_t index;
    uint32_t rng;
    uint32_t gain_q15;
    int muted;
    int paused;
    int channels;
    SampleFn ch0;
    SampleFn ch1;
    SampleFn extra;
} SimWriter;

static void writer_tick(SimWriter *w)
{
    if (w->paused) return;
    while (g_now_us >= w->next_us) {
        w->queued++;
        w->next_us += 10000.0 / (1.0 + w->ppm * 1e-6);
        if (w->queued < w->batch) continue;
        int16_t buf[480 * 4];
        const uint32_t gain = w->gain_q15 ? w->gain_q15 : 32767u;
        const uint32_t ms = (uint32_t)(g_now_us / 1000u);
        for (uint32_t b = 0u; b < w->queued; ++b) {
            if (w->channels == 4) {
                for (uint32_t i = 0u; i < 480u; ++i, ++w->index) {
                    buf[4u * i] = w->ch0(w->index);
                    buf[4u * i + 1u] = w->ch1 ? w->ch1(w->index) : w->ch0(w->index);
                    buf[4u * i + 2u] = w->extra ? w->extra(w->index) : w->ch0(w->index);
                    buf[4u * i + 3u] = w->extra ? w->extra(w->index) : w->ch0(w->index);
                }
                audio_tap_write4(g_tap, buf, 480u, gain, w->muted, ms);
            } else if (w->channels == 2) {
                for (uint32_t i = 0u; i < 480u; ++i, ++w->index) {
                    buf[2u * i] = w->ch0(w->index);
                    buf[2u * i + 1u] = w->ch1 ? w->ch1(w->index) : w->ch0(w->index);
                }
                audio_tap_write2(g_tap, buf, 480u, gain, w->muted, ms);
            } else {
                for (uint32_t i = 0u; i < 480u; ++i, ++w->index) buf[i] = w->ch0(w->index);
                audio_tap_write(g_tap, buf, 480u, gain, w->muted, ms);
            }
        }
        w->queued = 0u;
        w->batch = 1u + (lcg_next(&w->rng) % 4u);
    }
}

typedef struct {
    double b0, b1, b2;
    uint32_t rng;
} PinkGen;

static PinkGen g_pink0, g_pink1;

static void reset_pink(void)
{
    g_pink0 = (PinkGen){0.0, 0.0, 0.0, 17u};
    g_pink1 = (PinkGen){0.0, 0.0, 0.0, 9187u};
}

static int16_t gen_pink(PinkGen *p)
{
    const double w = ((int)lcg_next(&p->rng) - 16384) / 16384.0;
    p->b0 = 0.99765 * p->b0 + w * 0.0990460;
    p->b1 = 0.96300 * p->b1 + w * 0.2965164;
    p->b2 = 0.57000 * p->b2 + w * 1.0526913;
    return (int16_t)lrint((p->b0 + p->b1 + p->b2 + w * 0.1848) * (1024.0 / 3.0));
}

static int16_t src_ramp(uint64_t i) { return (int16_t)(i & 0x3fffu); }
static int16_t src_zero(uint64_t i) { (void)i; return 0; }
static int16_t src_const(uint64_t i) { (void)i; return 8192; }
static int16_t src_pink0(uint64_t i) { (void)i; return gen_pink(&g_pink0); }
static int16_t src_pink1(uint64_t i) { (void)i; return gen_pink(&g_pink1); }
static int16_t src_tone999(uint64_t i)
{
    return (int16_t)lrint(sin(2.0 * M_PI * 999.0 * (double)i / 48000.0) * 4000.0);
}
static int16_t src_square_fs(uint64_t i) { return (i % 97u) < 48u ? INT16_MAX : INT16_MIN; }
static int16_t src_speech(uint64_t i)
{
    const double t = (double)i / 48000.0;
    double env = (fmod(t, 1.0) < 0.2) ? 0.0 : 0.5 * (1.0 + sin(2.0 * M_PI * 3.0 * t));
    const double ph = 2.0 * M_PI * 140.0 * t;
    double sum = 0.0;
    for (int k = 1; k <= 8; ++k) sum += sin((double)k * ph) / (double)k;
    return (int16_t)(sum * (9000.0 / 8.0) * env);
}

static SampleFn g_delay_src;
static uint64_t g_delay_frames;
static int16_t src_delayed(uint64_t i)
{
    return (i >= g_delay_frames && g_delay_src) ? g_delay_src(i - g_delay_frames) : 0;
}

typedef struct {
    uint64_t frames;
    uint64_t bad_steps;
    uint64_t slips;
    uint64_t min_lag;
    uint64_t max_lag;
    double out_sq;
} SimResult;

static void reset_core(int bypass)
{
    g_tap = (PianoTapHeader *)(void *)g_tap_mem;
    audio_tap_init(g_tap);
    micns_free(&g_core);
    EXPECT(micns_init(&g_core, g_tap, bypass, host_us) == 0);
    EXPECT(micns_start(&g_core, g_tap) == 0);
}

static SimResult run_sim(SimWriter *w, uint32_t read_n, double seconds, int check_ramp,
                         uint64_t stall_at_ms, uint64_t stall_ms)
{
    static float out[MICNS_MAX_READ];
    SimResult res = {0, 0, 0, ~0ull, 0, 0.0};
    const double period_us = (double)read_n * 1e6 / 48000.0;
    double next_read = (double)g_now_us + period_us;
    const uint64_t end_us = g_now_us + (uint64_t)(seconds * 1e6);
    int16_t prev = -1;

    while (g_now_us < end_us) {
        writer_tick(w);
        if ((double)g_now_us >= next_read) {
            const uint64_t ms = g_now_us / 1000u;
            const int stalled = stall_ms && ms >= stall_at_ms && ms < stall_at_ms + stall_ms;
            if (!stalled) {
                const uint32_t got = micns_read(&g_core, out, read_n);
                for (uint32_t i = 0u; i < read_n; ++i) {
                    EXPECT(isfinite(out[i]) && out[i] >= -1.0f && out[i] <= 1.0f);
                    res.out_sq += (double)out[i] * (double)out[i];
                }
                if (check_ramp && got == read_n) {
                    for (uint32_t i = 0u; i < read_n; ++i) {
                        const int16_t v = (int16_t)lrintf(out[i] * 32768.0f);
                        if (prev >= 0) {
                            const int diff = (v - prev) & 0x3fff;
                            if (diff == 0 || diff == 2) res.slips++;
                            else if (diff != 1) res.bad_steps++;
                        }
                        prev = v;
                    }
                    const int16_t last = (int16_t)lrintf(out[read_n - 1u] * 32768.0f);
                    const uint64_t lag = (w->index - (uint64_t)last) & 0x3fffu;
                    if (lag < res.min_lag) res.min_lag = lag;
                    if (lag > res.max_lag) res.max_lag = lag;
                } else {
                    prev = -1;
                }
                res.frames += got;
            }
            next_read += period_us;
        }
        g_now_us += 250u;
    }
    return res;
}

static double snr_db(const MicNsStats *s)
{
    return 10.0 * log10(s->in_squares / (s->out_squares + 1e-12));
}

static void test_passthrough(double ppm, uint32_t read_n, double seconds)
{
    reset_core(1);
    SimWriter w = {ppm, (double)g_now_us, 0u, 1u, 0u, 3u, 0u, 0, 0, 1, src_ramp, NULL, NULL};
    SimResult r = run_sim(&w, read_n, seconds, 1, 0u, 0u);
    const MicNsStats *s = &g_core.s;
    EXPECT(s->anchors == 1u && s->missing == 0u && s->runs == 0u && s->lapped == 0u);
    EXPECT(r.bad_steps == 0u);
    if (r.slips > s->drops + s->repeats || r.slips + 8u < s->drops + s->repeats) {
        fprintf(stderr, "slip mismatch: ppm %+.0f n %u slips=%llu drops=%llu repeats=%llu\n",
                ppm, read_n, (unsigned long long)r.slips,
                (unsigned long long)s->drops, (unsigned long long)s->repeats);
    }
    EXPECT(r.slips <= s->drops + s->repeats && r.slips + 8u >= s->drops + s->repeats);
    const double expected_drift = 48000.0 * fabs(ppm) * 1e-6 * seconds;
    const uint64_t right = ppm > 0 ? s->drops : s->repeats;
    const uint64_t wrong = ppm > 0 ? s->repeats : s->drops;
    EXPECT(wrong <= 40u && right <= expected_drift + 100.0);
    if (ppm != 0.0) EXPECT((double)right >= expected_drift - MICNS_BAND - 580.0);
    else EXPECT(s->drops + s->repeats <= 40u);
    printf("passthrough ppm %+.0f read %u: drops %llu repeats %llu slips %llu lag %llu..%llu\n",
           ppm, read_n, (unsigned long long)s->drops, (unsigned long long)s->repeats,
           (unsigned long long)r.slips,
           (unsigned long long)r.min_lag, (unsigned long long)r.max_lag);
    EXPECT(r.min_lag >= 1u && r.max_lag <= MICNS_RESERVE + read_n + MICNS_BAND + 4u * 480u);
}

static void test_pink_and_silence(void)
{
    reset_pink();
    reset_core(0);
    SimWriter w = {0.0, (double)g_now_us, 0u, 1u, 0u, 5u, 0u, 0, 0, 1, src_pink0, NULL, NULL};
    (void)run_sim(&w, 512u, 10.0, 0, 0u, 0u);
    const double nr0 = snr_db(&g_core.s);
    const uint64_t b0 = g_core.s.blocks;
    EXPECT(b0 > 900u && nr0 >= 10.0 && g_core.s.missing == 0u);

    reset_pink();
    reset_core(0);
    w.ch0 = src_pink1;
    w.next_us = (double)g_now_us;
    (void)run_sim(&w, 512u, 10.0, 0, 0u, 0u);
    const double nr1 = snr_db(&g_core.s);
    const double nr_avg = 0.5 * (nr0 + nr1);
    printf("rnnoise: pink noise %.1f dB / %.1f dB (avg %.1f dB), vad %.3f, %.1f us/block\n",
           nr0, nr1, nr_avg,
           g_core.s.vad_sum / (double)g_core.s.blocks,
           (double)g_core.s.proc_ticks / (double)g_core.s.blocks);
    EXPECT(g_core.s.blocks > 900u && nr1 >= 20.0 && nr_avg >= 20.0 && g_core.s.missing == 0u);

    reset_core(0);
    w.ch0 = src_zero;
    w.next_us = (double)g_now_us;
    SimResult sil = run_sim(&w, 512u, 3.0, 0, 0u, 0u);
    EXPECT(sil.out_sq == 0.0 && g_core.s.blocks > 250u);
}

static void test_dual_wiener(void)
{
    /* Coherent speech at lag 0 matches mono path closely. */
    reset_core(0);
    SimWriter st = {0.0, (double)g_now_us, 0u, 1u, 0u, 11u, 0u, 0, 0, 2, src_speech, src_speech, NULL};
    SimResult rs = run_sim(&st, 512u, 8.0, 0, 0u, 0u);
    EXPECT(g_core.s.spatial > 400u && g_core.s.solo == 0u && g_core.s.lag == MICNS_SPATIAL_LAGS);

    reset_core(0);
    SimWriter mn = {0.0, (double)g_now_us, 0u, 1u, 0u, 11u, 0u, 0, 0, 1, src_speech, NULL, NULL};
    SimResult rm = run_sim(&mn, 512u, 8.0, 0, 0u, 0u);
    const double coh_db = 10.0 * log10(rs.out_sq / rm.out_sq);
    printf("dual: coherent speech %+.2f dB vs mono, lag %u\n", coh_db, g_core.s.lag);
    EXPECT(fabs(coh_db) < 1.0);

    /* Coherent speech with 8-frame endfire delay. */
    reset_core(0);
    g_delay_src = src_speech;
    g_delay_frames = 8u;
    SimWriter al = {0.0, (double)g_now_us, 0u, 1u, 0u, 11u, 0u, 0, 0, 2, src_speech, src_delayed, NULL};
    SimResult ra = run_sim(&al, 512u, 8.0, 0, 0u, 0u);
    EXPECT(g_core.s.spatial > 400u && g_core.s.lag == MICNS_SPATIAL_LAGS - 8u);
    const double aligned_db = 10.0 * log10(ra.out_sq / rm.out_sq);
    printf("dual: aligned speech (lag 8) %+.2f dB vs mono\n", aligned_db);
    EXPECT(fabs(aligned_db) < 1.5);

    /* Diffuse uncorrelated pink noise gets extra Wiener attenuation beyond RNNoise. */
    reset_pink();
    reset_core(0);
    SimWriter df = {0.0, (double)g_now_us, 0u, 1u, 0u, 13u, 0u, 0, 0, 2, src_pink0, src_pink1, NULL};
    (void)run_sim(&df, 512u, 10.0, 0, 0u, 0u);
    const double nr_dual = snr_db(&g_core.s);
    EXPECT(g_core.s.spatial > 900u && g_core.s.solo == 0u);

    reset_pink();
    reset_core(0);
    SimWriter dm = {0.0, (double)g_now_us, 0u, 1u, 0u, 13u, 0u, 0, 0, 1, src_pink0, NULL, NULL};
    (void)run_sim(&dm, 512u, 10.0, 0, 0u, 0u);
    const double nr_mono = snr_db(&g_core.s);
    printf("dual: diffuse noise %.1f dB (mono %.1f dB, +%.1f dB spatial)\n",
           nr_dual, nr_mono, nr_dual - nr_mono);
    EXPECT(nr_dual >= nr_mono + 3.0);

    /* Dead-mic fallback on both channels preserves live mic at unity. */
    reset_core(0);
    SimWriter d1 = {0.0, (double)g_now_us, 0u, 1u, 0u, 19u, 0u, 0, 0, 2, src_speech, src_zero, NULL};
    SimResult r1 = run_sim(&d1, 512u, 8.0, 0, 0u, 0u);
    EXPECT(g_core.s.solo > 600u && fabs(10.0 * log10(r1.out_sq / rm.out_sq)) < 0.5);

    reset_core(0);
    SimWriter d0 = {0.0, (double)g_now_us, 0u, 1u, 0u, 19u, 0u, 0, 0, 2, src_zero, src_speech, NULL};
    SimResult r0 = run_sim(&d0, 512u, 8.0, 0, 0u, 0u);
    EXPECT(g_core.s.solo > 600u && fabs(10.0 * log10(r0.out_sq / rm.out_sq)) < 0.5);
    printf("dual: dead-mic fallback verified on ch0 and ch1\n");
}

static void test_coherent_tone_and_fullscale(void)
{
    reset_core(0);
    SimWriter st = {0.0, (double)g_now_us, 0u, 1u, 0u, 7u, 0u, 0, 0, 2, src_tone999, src_tone999, NULL};
    (void)run_sim(&st, 512u, 2.5, 0, 0u, 0u);
    const double kept_st = 10.0 * log10(g_core.s.out_squares / g_core.s.in_squares);
    EXPECT(g_core.s.blocks >= 100u && g_core.s.spatial >= 100u && g_core.s.lag == MICNS_SPATIAL_LAGS);

    reset_core(0);
    SimWriter mn = {0.0, (double)g_now_us, 0u, 1u, 0u, 7u, 0u, 0, 0, 1, src_tone999, NULL, NULL};
    (void)run_sim(&mn, 512u, 2.5, 0, 0u, 0u);
    const double kept_mn = 10.0 * log10(g_core.s.out_squares / g_core.s.in_squares);
    EXPECT(fabs(kept_st - kept_mn) < 0.25);
    printf("tone: 999 Hz kept stereo %.3f dB vs mono %.3f dB\n", kept_st, kept_mn);

    /* Full-scale square and opposite-polarity stress verify zero NaN/Inf/OOB. */
    reset_core(0);
    SimWriter fs = {0.0, (double)g_now_us, 0u, 1u, 0u, 29u, 0u, 0, 0, 2, src_square_fs, src_square_fs, NULL};
    SimResult rfs = run_sim(&fs, 512u, 1.5, 0, 0u, 0u);
    EXPECT(g_core.s.blocks > 100u && g_core.s.missing == 0u && isfinite(rfs.out_sq));

    reset_core(0);
    g_delay_src = src_square_fs;
    g_delay_frames = 48u;
    SimWriter opp = {0.0, (double)g_now_us, 0u, 1u, 0u, 31u, 0u, 0, 0, 2, src_square_fs, src_delayed, NULL};
    SimResult ropp = run_sim(&opp, 512u, 1.5, 0, 0u, 0u);
    EXPECT(g_core.s.blocks > 100u && g_core.s.missing == 0u && isfinite(ropp.out_sq));
    printf("numerics: full-scale stereo/opposite-polarity clean (0 NaN/Inf, [-1,1])\n");
}

static void test_layouts_and_events(void)
{
    /* Quad tap uses samples 0/1 identically to stereo tap and ignores samples 2/3. */
    g_delay_src = src_pink0;
    g_delay_frames = 9u;
    reset_pink();
    reset_core(0);
    SimWriter s2 = {0.0, (double)g_now_us, 0u, 1u, 0u, 37u, 0u, 0, 0, 2, src_pink0, src_delayed, NULL};
    SimResult r2 = run_sim(&s2, 512u, 4.0, 0, 0u, 0u);
    reset_pink();
    reset_core(0);
    SimWriter s4 = {0.0, (double)g_now_us, 0u, 1u, 0u, 37u, 0u, 0, 0, 4, src_pink0, src_delayed, src_pink1};
    SimResult r4 = run_sim(&s4, 512u, 4.0, 0, 0u, 0u);
    EXPECT(r2.out_sq == r4.out_sq && g_core.s.spatial > 0u && g_core.s.missing == 0u);

    /* Full pending batch flips mono <-> stereo cleanly. */
    static float out[512];
    reset_pink();
    reset_core(0);
    SimWriter fl = {0.0, (double)g_now_us, 0u, 1u, 0u, 41u, 0u, 0, 0, 1, src_pink0, NULL, NULL};
    (void)run_sim(&fl, 512u, 1.0, 0, 0u, 0u);
    for (int step = 0; step < 4; ++step) {
        const uint64_t ch_prev = g_core.s.changes;
        fl.channels = (step & 1) ? 2 : 1;
        fl.ch1 = (fl.channels == 2) ? src_pink1 : NULL;
        fl.batch = 4u;
        const uint64_t start_w = audio_tap_written(g_tap);
        while (audio_tap_written(g_tap) - start_w < 1920u) { g_now_us += 250u; writer_tick(&fl); }
        fl.channels = (fl.channels == 2) ? 1 : 2;
        fl.ch1 = (fl.channels == 2) ? src_pink1 : NULL;
        fl.batch = 1u;
        while (audio_tap_written(g_tap) - start_w < 2400u) { g_now_us += 250u; writer_tick(&fl); }
        (void)micns_read(&g_core, out, 512u);
        EXPECT(g_core.s.changes == ch_prev + 1u && !g_core.primed);
    }
    (void)run_sim(&fl, 512u, 1.0, 0, 0u, 0u);
    EXPECT(g_core.s.changes == 4u && g_core.primed && g_core.s.missing == 0u);

    /* Session bump, underrun, stall, mute, half gain, null tap, and counter wrap. */
    reset_core(1);
    SimWriter ev = {0.0, (double)g_now_us, 0u, 1u, 0u, 43u, 0u, 0, 0, 1, src_ramp, NULL, NULL};
    (void)run_sim(&ev, 512u, 2.0, 1, 0u, 0u);
    __atomic_add_fetch(&g_tap->run, 1u, __ATOMIC_RELEASE);
    SimResult rv = run_sim(&ev, 512u, 1.5, 1, 0u, 0u);
    EXPECT(g_core.s.runs == 1u && rv.bad_steps == 0u);

    const uint64_t miss_before = g_core.s.missing;
    ev.paused = 1;
    (void)run_sim(&ev, 512u, 0.3, 0, 0u, 0u);
    EXPECT(g_core.s.missing > miss_before && !g_core.primed);
    ev.paused = 0;
    ev.next_us = (double)g_now_us;
    (void)run_sim(&ev, 512u, 1.5, 1, 0u, 0u);
    EXPECT(g_core.primed);

    const uint64_t anc_before = g_core.s.anchors;
    (void)run_sim(&ev, 512u, 2.5, 0, (g_now_us / 1000u) + 400u, 500u);
    EXPECT(g_core.s.lapped >= 1u && g_core.s.anchors > anc_before);

    ev.muted = 1;
    for (int i = 0; i < 60; ++i) {
        for (int k = 0; k < 43; ++k) { g_now_us += 250u; writer_tick(&ev); }
        (void)micns_read(&g_core, out, 512u);
    }
    for (int i = 0; i < 512; ++i) EXPECT(out[i] == 0.0f);
    EXPECT(g_core.s.muted >= 512u * 40u);

    ev.muted = 0;
    ev.gain_q15 = 16384u;
    ev.ch0 = src_const;
    for (int i = 0; i < 60; ++i) {
        for (int k = 0; k < 43; ++k) { g_now_us += 250u; writer_tick(&ev); }
        (void)micns_read(&g_core, out, 512u);
    }
    for (int i = 0; i < 512; ++i) EXPECT(fabsf(out[i] - 0.125f) < 1e-3f);

    MicNs empty;
    EXPECT(micns_init(&empty, NULL, 1, NULL) == 0);
    out[0] = 1.0f;
    EXPECT(micns_read(&empty, out, 512u) == 0u && out[0] == 0.0f && empty.s.startup == 512u);
    micns_free(&empty);

    /* Counter wraparound + MICNS_MAX_READ cap. */
    static float big[MICNS_MAX_READ + 2u];
    static int16_t fill_buf[MICNS_MAX_READ + MICNS_RESERVE + MICNS_BLOCK];
    reset_core(1);
    __atomic_store_n(&g_tap->written, UINT64_MAX - 15u, __ATOMIC_RELEASE);
    EXPECT(micns_read(&g_core, big, 1u) == 0u);
    for (size_t i = 0u; i < sizeof(fill_buf) / sizeof(fill_buf[0]); ++i) fill_buf[i] = 8192;
    audio_tap_write(g_tap, fill_buf, (uint32_t)(sizeof(fill_buf) / sizeof(fill_buf[0])), 32767u, 0, 0u);
    big[MICNS_MAX_READ] = big[MICNS_MAX_READ + 1u] = 1.0f;
    EXPECT(micns_read(&g_core, big, MICNS_MAX_READ + 1u) == MICNS_MAX_READ);
    for (uint32_t i = 0u; i < MICNS_MAX_READ; ++i) EXPECT(big[i] == 0.25f);
    EXPECT(big[MICNS_MAX_READ] == 0.0f && big[MICNS_MAX_READ + 1u] == 1.0f);
    printf("layouts/events/bounds: verified\n");
}

/* Deterministic input for stream-boundary checks. No devices or audio files. */
static void put_pairs(int16_t left, int16_t right, unsigned blocks)
{
    int16_t pair[2 * MICNS_BLOCK];
    for (unsigned i = 0; i < MICNS_BLOCK; ++i) {
        pair[2*i] = left;
        pair[2*i+1] = right;
    }
    for (unsigned i = 0; i < blocks; ++i)
        audio_tap_write2(g_tap, pair, MICNS_BLOCK, 32767u, 0, i*10u);
}

static void expect_silence(const float *out)
{
    for (unsigned i = 0; i < MICNS_BLOCK; ++i) EXPECT(out[i] == 0.0f);
}

static unsigned tick_count, change_tick;
static uint64_t change_run_during_read(void)
{
    if (++tick_count == change_tick) __atomic_add_fetch(&g_tap->run, 1u, __ATOMIC_RELEASE);
    return tick_count;
}

static void test_epoch_and_spatial_edges(void)
{
    float out[MICNS_BLOCK];
    reset_core(0);
    audio_tap_layout(g_tap, 2);
    EXPECT(!micns_read(&g_core, out, MICNS_BLOCK));
    put_pairs(0, 4000, 1);
    EXPECT(!micns_read(&g_core, out, MICNS_BLOCK));
    EXPECT(g_core.pick == 2 && g_core.s.solo == 1);
    EXPECT(g_core.s.in_squares == (double)MICNS_BLOCK * 4000 * 4000);
    put_pairs(2000, 4000, 1);
    EXPECT(!micns_read(&g_core, out, MICNS_BLOCK));
    EXPECT(g_core.pick == 0 && g_core.s.in_squares == (double)MICNS_BLOCK * 20000000);

    for (int bypass = 0; bypass <= 1; ++bypass) {
        reset_core(bypass);
        put_pairs(5000, 5000, 6); // predates StartIO's first callback
        EXPECT(!micns_read(&g_core, out, MICNS_BLOCK));
        expect_silence(out);
        put_pairs(0, 0, 6);
        EXPECT(micns_read(&g_core, out, MICNS_BLOCK) == MICNS_BLOCK);
        expect_silence(out);
        put_pairs(5000, 5000, 1);
        (void)micns_read(&g_core, out, MICNS_BLOCK);
        // Same channel count after two changes must still invalidate the FIFO.
        audio_tap_layout(g_tap, 4);
        audio_tap_layout(g_tap, 2);
        EXPECT(!micns_current(&g_core) && !micns_fill(&g_core));
        EXPECT(!micns_read(&g_core, out, MICNS_BLOCK));
        EXPECT(!g_core.primed && !g_core.block_fill && g_core.s.changes == 1u);
        expect_silence(out);
        put_pairs(0, 0, 6);
        EXPECT(micns_read(&g_core, out, MICNS_BLOCK) == MICNS_BLOCK);
        expect_silence(out);
        // A reader stalled for less than the ring capacity can still have
        // obsolete audio in its processed FIFO and recurrent state.
        put_pairs(4000, 4000, 1);
        (void)micns_read(&g_core, out, MICNS_BLOCK);
        put_pairs(0, 0, 20);
        EXPECT(micns_read(&g_core, out, MICNS_BLOCK) == MICNS_BLOCK);
        EXPECT(g_core.s.excess == 1 && g_core.primed);
        expect_silence(out);
        __atomic_add_fetch(&g_tap->layout_gen, 1u, __ATOMIC_RELEASE);
        EXPECT(!micns_read(&g_core, out, MICNS_BLOCK));
        EXPECT(!g_core.anchored && !g_core.primed);
        expect_silence(out);
        __atomic_add_fetch(&g_tap->layout_gen, 1u, __ATOMIC_RELEASE);
        EXPECT(!micns_read(&g_core, out, MICNS_BLOCK));
        expect_silence(out);
    }

    // Force a concurrent session rollover after the snapshot, either inside
    // the first block or just before publishing the finished callback.
    for (unsigned when = 2; when <= 14; when += 12) {
        reset_core(1);
        audio_tap_layout(g_tap, 2);
        EXPECT(!micns_read(&g_core, out, MICNS_BLOCK));
        tick_count = 0;
        change_tick = when;
        g_core.ticks = change_run_during_read;
        put_pairs(5000, 5000, 6);
        EXPECT(!micns_read(&g_core, out, MICNS_BLOCK));
        EXPECT(tick_count >= when && !g_core.primed && !g_core.s.delivered && !g_core.s.first_sound);
        expect_silence(out);
        g_core.ticks = host_us;
        EXPECT(!micns_read(&g_core, out, MICNS_BLOCK));
        put_pairs(0, 0, 6);
        EXPECT(micns_read(&g_core, out, MICNS_BLOCK) == MICNS_BLOCK);
        expect_silence(out);
    }

    for (unsigned zero_gain = 0; zero_gain <= 1; ++zero_gain) {
        reset_core(1);
        audio_tap_layout(g_tap, 2);
        EXPECT(!micns_read(&g_core, out, MICNS_BLOCK));
        put_pairs(7000, 7000, 6);
        EXPECT(micns_read(&g_core, out, MICNS_BLOCK) == MICNS_BLOCK && out[0] > 0);
        // Exercise the read-side gate even with a legacy writer that only
        // changes the control word and leaves the run/layout unchanged.
        if (zero_gain) __atomic_store_n(&g_tap->gain_q15, 0u, __ATOMIC_RELEASE);
        else __atomic_store_n(&g_tap->muted, 1u, __ATOMIC_RELEASE);
        EXPECT(!micns_current(&g_core));
        EXPECT(!micns_read(&g_core, out, MICNS_BLOCK));
        expect_silence(out);
        __atomic_store_n(&g_tap->muted, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_tap->gain_q15, 32767u, __ATOMIC_RELEASE);
        EXPECT(!micns_read(&g_core, out, MICNS_BLOCK));
        expect_silence(out);
        put_pairs(0, 0, 6);
        EXPECT(micns_read(&g_core, out, MICNS_BLOCK) == MICNS_BLOCK);
        expect_silence(out);
    }
}

static void test_discontinuous_input(void)
{
    // 5 ms DMA, a 10 ms processor and a 512-frame consumer have different
    // boundaries. Drain the FIFO midway through a processor block.
    for (int bypass = 0; bypass <= 1; ++bypass) {
        reset_core(bypass);
        audio_tap_layout(g_tap, 2);
        float out[512];
        EXPECT(!micns_read(&g_core, out, 512u));
        int16_t pair[480];
        for (int i = 0; i < 240; ++i)
            pair[2*i] = pair[2*i+1] = (int16_t)(1000 * (i % 15 - 7));
        audio_tap_write2(g_tap, pair, 240, 32767, 0, 0);
        EXPECT(!micns_read(&g_core, out, 512u) && g_core.block_fill == 240u);
        for (unsigned i = 0; i < 6; ++i) EXPECT(!micns_read(&g_core, out, 512u));
        EXPECT(!micns_fill(&g_core) && !g_core.block_fill);
        for (unsigned i = 0; i < 13; ++i) audio_tap_write2(g_tap, pair, 240, 32767, 0, i * 5);
        EXPECT(micns_read(&g_core, out, 512u) == 512u && g_core.block_fill == 240u);
        unsigned partial = 0;
        for (unsigned j = 0; j < 30; ++j) {
            const unsigned n = micns_read(&g_core, out, 512u);
            if (n && n < 512u) {
                ++partial;
                if (bypass) EXPECT(out[0] != 0.0f || out[1] != 0.0f);
            }
            for (unsigned i = n; i < 512; ++i) EXPECT(out[i] == 0);
        }
        EXPECT(partial == 1 && !g_core.primed && g_core.s.missing > 0);
        EXPECT(!g_core.block_fill && !micns_fill(&g_core));
        put_pairs(0, 0, 6);  // 2880 < 512 + reserve
        EXPECT(!micns_read(&g_core, out, 512u));
        for (unsigned j = 0; j < 10; ++j) {
            put_pairs(0, 0, 1);
            EXPECT(micns_read(&g_core, out, 512u) == 512u);
            for (unsigned i = 0; i < 512; ++i) EXPECT(out[i] == 0);
        }
    }
}

int main(void)
{
    test_passthrough(0.0, 512u, 60.0);
    test_passthrough(200.0, 512u, 60.0);
    test_passthrough(-200.0, 512u, 60.0);
    test_passthrough(150.0, 480u, 150.0);
    test_passthrough(-150.0, 4096u, 150.0);
    test_pink_and_silence();
    test_dual_wiener();
    test_coherent_tone_and_fullscale();
    test_layouts_and_events();
    test_epoch_and_spatial_edges();
    test_discontinuous_input();
    micns_free(&g_core);
    printf("PASS micns: %u checks\n", g_checks);
    return 0;
}
