/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Clean-room implementation of the PTAP -> drift-controlled FIFO -> RNNoise +
 * dual-mic endfire coherence Wiener noise-reduction engine (MicNsCore.h).
 */
#include "MicNsCore.h"

#include <math.h>
#include <string.h>
#include "rnnoise.h"

#define MICNS_FIFO_MASK (MICNS_FIFO - 1u)
#define MICNS_FP_SCALE 64
#define MICNS_INT16_INV (1.0f / 32768.0f)
#define MICNS_Q15_INV (1.0f / 32767.0f)
#define MICNS_DEAD_ENTER 0.01f
#define MICNS_DEAD_EXIT 0.05f
#define MICNS_ENERGY_ALPHA 0.125f
#define MICNS_GAIN_ATTACK 0.125f
#define MICNS_GAIN_RELEASE 0.5f

_Static_assert((MICNS_FIFO & MICNS_FIFO_MASK) == 0u, "MICNS_FIFO must be a power of two");
_Static_assert(MICNS_MAX_READ + MICNS_RESERVE + MICNS_EXCESS + 2u * MICNS_BLOCK <= MICNS_FIFO,
               "MICNS_FIFO must accommodate max read, reserve, excess, and two blocks");

static inline uint32_t ring_depth(const MicNs *m)
{
    return (uint32_t)(m->head - m->tail);
}

typedef struct {
    uint64_t written;
    uint32_t run, layout_gen, channels, gain;
    int quiet;
} TapView;

/* One bounded snapshot. A reader overlapping a layout update must not
 * spin in the audio callback or combine a new epoch with an old cursor. */
static int snapshot(const PianoTapHeader *tap, TapView *view)
{
    view->run = __atomic_load_n(&tap->run, __ATOMIC_ACQUIRE);
    view->layout_gen = __atomic_load_n(&tap->layout_gen, __ATOMIC_ACQUIRE);
    if (view->layout_gen & 1u) return 0;
    view->written = audio_tap_written(tap);
    view->channels = audio_tap_channels(tap);
    view->gain = __atomic_load_n(&tap->gain_q15, __ATOMIC_ACQUIRE);
    view->quiet = !view->gain || __atomic_load_n(&tap->muted, __ATOMIC_ACQUIRE);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return (view->channels == 0u || view->channels == 1u || view->channels == 2u ||
            view->channels == 4u) &&
           view->layout_gen == __atomic_load_n(&tap->layout_gen, __ATOMIC_ACQUIRE) &&
           view->run == __atomic_load_n(&tap->run, __ATOMIC_ACQUIRE);
}

int micns_current(const MicNs *m)
{
    TapView view;
    return m && m->tap && m->anchored && snapshot(m->tap, &view) &&
           view.run == m->run && view.layout_gen == m->layout_gen &&
           view.channels == m->channels && view.quiet == m->quiet;
}

static inline uint64_t read_clock(const MicNs *m)
{
    return m->ticks ? m->ticks() : 0u;
}

static void warmup_rnnoise(DenoiseState *st)
{
    float zeros[MICNS_BLOCK] = {0.0f};
    float scratch[MICNS_BLOCK];
    (void)rnnoise_process_frame(st, scratch, zeros);
}

static void rebuild_denoiser(MicNs *m)
{
    if (m->st) {
        rnnoise_destroy(m->st);
        m->st = NULL;
    }
    if (m->bypass) return;
    m->st = rnnoise_create(NULL);
    if (m->st) warmup_rnnoise(m->st);
}

static void reset_pipeline_state(MicNs *m)
{
    m->anchored = 0;
    m->primed = 0;
    m->head = 0u;
    m->tail = 0u;
    m->block_fill = 0u;
    m->startup_idle = 0u;
    m->avg = 0;
    m->setpoint = 0;
    m->samples = 0u;
    m->last = 0;
    m->last1 = 0;
    m->pick = 0;
    m->e0 = 0.0f;
    m->e1 = 0.0f;
    m->gain = 1.0f;
    m->lag = 0;
}

void micns_flush(MicNs *m)
{
    if (!m) return;
    if (m->anchored && m->st) {
        rnnoise_reset(m->st);
        warmup_rnnoise(m->st);
    }
    reset_pipeline_state(m);
}

static void reanchor(MicNs *m, const TapView *view)
{
    micns_flush(m);
    m->cursor = view->written;
    m->run = view->run;
    m->layout_gen = view->layout_gen;
    m->channels = view->channels;
    m->quiet = view->quiet;
    m->anchored = 1;
    m->s.anchors++;
}

int micns_init(MicNs *m, const PianoTapHeader *tap, int bypass, uint64_t (*ticks)(void))
{
    if (!m) return -1;
    memset(m, 0, sizeof(*m));
    m->tap = tap;
    m->bypass = bypass;
    m->ticks = ticks;
    m->gain = 1.0f;
    rebuild_denoiser(m);
    return (bypass || m->st != NULL) ? 0 : -1;
}

int micns_start(MicNs *m, const PianoTapHeader *tap)
{
    if (!m) return -1;
    m->tap = tap;
    rebuild_denoiser(m);
    reset_pipeline_state(m);
    m->channels = tap ? audio_tap_channels(tap) : 0u;
    memset(&m->s, 0, sizeof(m->s));
    return (m->bypass || m->st != NULL) ? 0 : -1;
}

void micns_free(MicNs *m)
{
    if (!m) return;
    if (m->st) {
        rnnoise_destroy(m->st);
        m->st = NULL;
    }
    m->tap = NULL;
    reset_pipeline_state(m);
}

uint32_t micns_fill(const MicNs *m)
{
    if (!micns_current(m)) return 0u;
    const uint64_t pending = audio_tap_written(m->tap) - m->cursor;
    if (pending > PIANO_TAP_FRAMES) return 0u;
    return (uint32_t)pending + m->block_fill + ring_depth(m);
}

/* Estimate dual-mic coherence Wiener gain from the first two interleaved channels.
 * Searches positive cross-correlation lags in [-MICNS_SPATIAL_LAGS, +MICNS_SPATIAL_LAGS]
 * over the interior window, falling back to single-channel RNNoise if one mic is dead. */
static float compute_spatial_wiener(MicNs *m)
{
    const float *c0 = m->block;
    const float *c1 = m->block1;
    const uint32_t len = MICNS_BLOCK;
    const uint32_t max_lag = MICNS_SPATIAL_LAGS;
    const uint32_t span = len - 2u * max_lag;

    double sum0 = 0.0, sum1 = 0.0;
    for (uint32_t i = 0u; i < len; ++i) {
        sum0 += (double)c0[i] * (double)c0[i];
        sum1 += (double)c1[i] * (double)c1[i];
    }
    m->e0 += ((float)(sum0 / (double)len) - m->e0) * MICNS_ENERGY_ALPHA;
    m->e1 += ((float)(sum1 / (double)len) - m->e1) * MICNS_ENERGY_ALPHA;

    if (m->pick == 0) {
        if (m->e1 < m->e0 * MICNS_DEAD_ENTER) m->pick = 1;
        else if (m->e0 < m->e1 * MICNS_DEAD_ENTER) m->pick = 2;
    } else if (m->pick == 1 && m->e1 > m->e0 * MICNS_DEAD_EXIT) {
        m->pick = 0;
    } else if (m->pick == 2 && m->e0 > m->e1 * MICNS_DEAD_EXIT) {
        m->pick = 0;
    }

    if (m->pick != 0) {
        m->gain += (1.0f - m->gain) * MICNS_GAIN_RELEASE;
        if (!isfinite(m->gain) || m->gain < MICNS_SPATIAL_FLOOR) m->gain = 1.0f;
        if (m->gain > 1.0f) m->gain = 1.0f;
        m->s.solo++;
        return m->gain;
    }

    double best_corr = 0.0;
    int32_t best_lag = m->lag;
    for (int32_t lag = -(int32_t)max_lag; lag <= (int32_t)max_lag; ++lag) {
        double acc = 0.0;
        for (uint32_t i = max_lag; i < max_lag + span; ++i)
            acc += (double)c0[i] * (double)c1[(int32_t)i - lag];
        if (acc > best_corr) {
            best_corr = acc;
            best_lag = lag;
        }
    }
    m->lag = best_lag;
    m->s.lag = (uint32_t)(best_lag + (int32_t)max_lag);

    double coh = 0.0, diff = 0.0;
    for (uint32_t i = max_lag; i < max_lag + span; ++i) {
        const double a = (double)c0[i];
        const double b = (double)c1[(int32_t)i - best_lag];
        const double s = a + b;
        const double d = a - b;
        coh += s * s;
        diff += d * d;
    }
    coh /= 4.0 * (double)span;
    diff /= 4.0 * (double)span;

    double w = (coh > 1.0) ? (1.0 - diff / coh) : 1.0;
    if (!isfinite(w) || w < (double)MICNS_SPATIAL_FLOOR) w = (double)MICNS_SPATIAL_FLOOR;
    if (w > 1.0) w = 1.0;
    const float target = (float)w;
    m->gain += (target - m->gain) * (target > m->gain ? MICNS_GAIN_RELEASE : MICNS_GAIN_ATTACK);
    if (!isfinite(m->gain) || m->gain < MICNS_SPATIAL_FLOOR) m->gain = MICNS_SPATIAL_FLOOR;
    if (m->gain > 1.0f) m->gain = 1.0f;
    m->s.spatial++;
    return m->gain;
}

static void run_block(MicNs *m)
{
    float processed[MICNS_BLOCK];
    const int use_spatial = (m->channels == 2u || m->channels == 4u) && (m->st != NULL);
    const float spatial_g = use_spatial ? compute_spatial_wiener(m) : 1.0f;
    // The coherence pass may have selected a new source for this block.
    const float *src = (m->pick == 2) ? m->block1 : m->block;

    const uint64_t t0 = read_clock(m);
    if (m->st) m->s.vad_sum += (double)rnnoise_process_frame(m->st, processed, src);
    else memcpy(processed, src, sizeof(processed));
    if (m->ticks) {
        const uint64_t dt = read_clock(m) - t0;
        m->s.proc_ticks += dt;
        if (dt > m->s.proc_max_ticks) m->s.proc_max_ticks = dt;
    }

    if (ring_depth(m) + MICNS_BLOCK > MICNS_FIFO) {
        m->tail += MICNS_BLOCK;
        m->s.excess++;
    }

    double e_in = 0.0, e_out = 0.0;
    for (uint32_t i = 0u; i < MICNS_BLOCK; ++i) {
        float sample = isfinite(processed[i]) ? (processed[i] * spatial_g) : 0.0f;
        if (!isfinite(sample)) sample = 0.0f;
        e_in += (double)src[i] * (double)src[i];
        e_out += (double)sample * (double)sample;
        float norm = sample * MICNS_INT16_INV;
        if (norm > 1.0f) norm = 1.0f;
        else if (norm < -1.0f) norm = -1.0f;
        m->fifo[(uint32_t)(m->head + i) & MICNS_FIFO_MASK] = norm;
    }
    m->s.in_squares += e_in;
    m->s.out_squares += e_out;
    m->head += MICNS_BLOCK;
    m->block_fill = 0u;
    m->s.blocks++;
}

static inline void enqueue_pair(MicNs *m, int16_t ch0, int16_t ch1)
{
    m->block[m->block_fill] = (float)ch0;
    m->block1[m->block_fill] = (float)ch1;
    m->block_fill++;
    m->last = ch0;
    m->last1 = ch1;
    if (m->block_fill == MICNS_BLOCK) run_block(m);
}

static int drain_tap(MicNs *m, uint64_t written)
{
    int16_t buf[1024];
    const uint32_t cap = (uint32_t)(sizeof(buf) / sizeof(buf[0]));
    const uint32_t ch = m->channels;
    const uint32_t max_frames = cap / ch;
    uint64_t pending = written - m->cursor;

    while (pending > 0u) {
        const uint32_t take = pending > max_frames ? max_frames : (uint32_t)pending;
        if (!audio_tap_read(m->tap, m->cursor, buf, take, ch, cap)) {
            m->s.lapped++;
            micns_flush(m);
            return -1;
        }
        m->cursor += take;
        pending -= take;
        if (ch == 2u) {
            for (uint32_t i = 0u; i < take; ++i) enqueue_pair(m, buf[2u * i], buf[2u * i + 1u]);
        } else if (ch == 4u) {
            for (uint32_t i = 0u; i < take; ++i) enqueue_pair(m, buf[4u * i], buf[4u * i + 1u]);
        } else {
            for (uint32_t i = 0u; i < take; ++i) enqueue_pair(m, buf[i], buf[i]);
        }
    }
    return 0;
}

uint32_t micns_read(MicNs *m, float *out, uint32_t n)
{
    if (!out || n == 0u) return 0u;
    if (!m) {
        memset(out, 0, n * sizeof(*out));
        return 0u;
    }

    const uint64_t t0 = read_clock(m);
    m->s.reads++;
    const uint32_t served = n > MICNS_MAX_READ ? MICNS_MAX_READ : n;
    uint32_t got = 0u;

    if (!m->tap) {
        memset(out, 0, n * sizeof(*out));
        m->s.startup += n;
        return 0u;
    }

    TapView view;
    if (!snapshot(m->tap, &view)) {
        micns_flush(m);
        memset(out, 0, n * sizeof(*out));
        m->s.startup += n;
        return 0u;
    }
    if (!m->anchored) {
        reanchor(m, &view);
    } else if (view.run != m->run || view.quiet != m->quiet) {
        m->s.runs++;
        reanchor(m, &view);
    } else if (!m->channels && view.channels && view.layout_gen == m->layout_gen + 2u) {
        // An empty tap can publish its first layout after the initial read.
        // No previous channels exist whose samples could alias this layout.
        m->channels = view.channels;
        m->layout_gen = view.layout_gen;
    } else if (view.layout_gen != m->layout_gen || view.channels != m->channels) {
        m->s.changes++;
        reanchor(m, &view);
    }
    if (!view.channels) {
        m->cursor = view.written;
        memset(out, 0, n * sizeof(*out));
        m->s.startup += n;
        return 0u;
    }
    if (view.written - m->cursor > PIANO_TAP_FRAMES - 2u * MICNS_BLOCK) {
        m->s.lapped++;
        reanchor(m, &view);
    }

    const uint32_t raw = (uint32_t)(view.written - m->cursor);
    // Before priming, there is no FIFO underrun to mark a stopped producer.
    // Age the pending partial block using the consumer's sample clock.
    if (raw) m->startup_idle = 0;
    else if (!m->primed && (m->block_fill || ring_depth(m))) {
        m->startup_idle += served;
        if (m->startup_idle >= MICNS_RESERVE + MICNS_BLOCK) reanchor(m, &view);
    }
    uint32_t depth = raw + m->block_fill + ring_depth(m);
    const uint32_t target = served + MICNS_RESERVE;

    if (m->primed && depth > (uint32_t)(m->setpoint / MICNS_FP_SCALE) + MICNS_EXCESS) {
        // A large discontinuity invalidates the processed FIFO, partial
        // block and recurrent state as well as the old raw samples.
        m->s.excess++;
        reanchor(m, &view);
        m->cursor -= raw < target ? raw : target;
    }

    if (m->primed) {
        int slip = 0;
        if (m->samples < MICNS_SETTLE) {
            m->avg += ((int32_t)depth * MICNS_FP_SCALE - m->avg) / (int32_t)(m->samples + 1u);
            if (++m->samples == MICNS_SETTLE) m->setpoint = m->avg;
        } else {
            m->avg += ((int32_t)depth * MICNS_FP_SCALE - m->avg) / MICNS_FP_SCALE;
            const int32_t band = (int32_t)MICNS_BAND * MICNS_FP_SCALE;
            if (m->avg > m->setpoint + band) slip = 1;
            else if (m->avg < m->setpoint - band) slip = -1;
        }

        if (slip > 0 && raw) {
            m->cursor++;
            m->s.drops++;
        }
        if (drain_tap(m, view.written) == 0 && slip < 0) {
            enqueue_pair(m, m->last, m->last1);
            m->s.repeats++;
        }
    } else {
        (void)drain_tap(m, view.written);
        depth = m->block_fill + ring_depth(m);
        if (depth >= target && ring_depth(m) >= served) {
            const uint32_t over = depth - target;
            const uint32_t avail_trim = ring_depth(m) - served;
            m->tail += over < avail_trim ? over : avail_trim;
            m->primed = 1;
            m->s.prime_written = m->cursor;
            m->s.prime_target = m->block_fill + ring_depth(m);
            m->setpoint = (int32_t)target * MICNS_FP_SCALE;
            m->avg = m->setpoint;
            m->samples = 0u;
        }
    }

    const uint64_t first_sound = m->s.first_sound;
    if (m->primed) {
        const uint32_t have = ring_depth(m);
        got = have < served ? have : served;
        const float gain = (float)view.gain * MICNS_Q15_INV;
        for (uint32_t i = 0u; i < got; ++i) {
            float v = view.quiet ? 0.0f : (m->fifo[(uint32_t)(m->tail + i) & MICNS_FIFO_MASK] * gain);
            if (!isfinite(v)) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            else if (v < -1.0f) v = -1.0f;
            out[i] = v;
            if (v != 0.0f && m->s.first_sound == 0u) m->s.first_sound = m->s.delivered + i + 1u;
        }
        m->tail += got;
        m->s.delivered += got;
        if (view.quiet) m->s.muted += got;
        if (got < served) {
            m->s.missing += served - got;
            // Keep the valid prefix already copied. A partial 480-frame
            // block or an RNNoise tail must not reappear after a stall.
            // Anchor on the original snapshot, preserving later writes.
            reanchor(m, &view);
        }
    } else {
        m->s.startup += served;
    }

    if (got < n) memset(out + got, 0, (n - got) * sizeof(*out));
    if (n > served) m->s.missing += n - served;

    if (m->ticks) {
        const uint64_t dt = read_clock(m) - t0;
        m->s.read_ticks += dt;
        if (dt > m->s.read_max_ticks) m->s.read_max_ticks = dt;
    }
    // A whole read spans several PTAP reads and RNNoise calls. A successful
    // per-chunk seqlock check alone cannot protect that entire interval.
    if (!micns_current(m)) {
        m->s.first_sound = first_sound;
        m->s.delivered -= got;
        if (view.quiet) m->s.muted -= got;
        m->s.startup += got;
        micns_flush(m);
        memset(out, 0, n * sizeof(*out));
        return 0u;
    }
    return got;
}
