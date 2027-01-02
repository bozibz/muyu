/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Shared single-writer ring ABI ("PTAP" v3) carrying 48 kHz S16 capture
 * periods from MuyuAudioBackend to the userland noise-reduction AudioServerPlugIn.
 * Its optional echo reducer never exposes the playback reference on the ring.
 *
 * Memory layout (64-byte header + 16384 * 4 * sizeof(int16_t) ring = 131136 bytes):
 *   +0   magic (0x50415450 "PTAP"), version (3), frames (16384), rate (48000)
 *   +16  written (uint64_t monotonic frame count; published with release semantics)
 *   +24  run (capture session epoch), gain_q15 (0..32767), muted (0/1), write_ms
 *   +40  clients, opens, refused, periods
 *   +56  channels (1 mono, 2 stereo pair, 4 quad), layout_gen (seqlock: even=stable, odd=updating)
 *
 * Single writer, arbitrary read-only readers. On ARM64, layout transitions use
 * explicit release/acquire barriers so readers never observe a torn channel count
 * or mix samples from two layouts.
 */
#ifndef MUYU_AUDIO_TAP_H
#define MUYU_AUDIO_TAP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_TAP_MAGIC 0x50415450u
#define PIANO_TAP_VERSION 3u
#define PIANO_TAP_RATE 48000u
#define PIANO_TAP_FRAMES 16384u
#define PIANO_TAP_CHANNELS 4u
#define PIANO_TAP_MASK (PIANO_TAP_FRAMES - 1u)
#define PIANO_TAP_SAMPLE_MASK (PIANO_TAP_FRAMES * PIANO_TAP_CHANNELS - 1u)
#define PIANO_TAP_HEADER_BYTES 64u
#define PIANO_TAP_BYTES (PIANO_TAP_HEADER_BYTES + PIANO_TAP_FRAMES * 2u * PIANO_TAP_CHANNELS)
#define PIANO_TAP_MEMORY 0u
#define PIANO_TAP_SERVICE "piano-mic-tap"
#define PIANO_TAP_USER_CLIENT "PianoMicTapUserClient"
#define PIANO_TAP_ENTITLEMENT "com.apple.private.audio.driver-host"

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t frames;
    uint32_t rate;
    uint64_t written;
    uint32_t run;
    uint32_t gain_q15;
    uint32_t muted;
    uint32_t write_ms;
    uint32_t clients;
    uint32_t opens;
    uint32_t refused;
    uint32_t periods;
    uint32_t channels;
    uint32_t layout_gen;
} PianoTapHeader;

#ifndef __cplusplus
_Static_assert(sizeof(PianoTapHeader) == PIANO_TAP_HEADER_BYTES,
               "PianoTapHeader must be exactly 64 bytes");
#else
static_assert(sizeof(PianoTapHeader) == PIANO_TAP_HEADER_BYTES,
              "PianoTapHeader must be exactly 64 bytes");
#endif

static inline int16_t *audio_tap_ring(PianoTapHeader *hdr)
{
    return (int16_t *)(void *)((uint8_t *)hdr + PIANO_TAP_HEADER_BYTES);
}

static inline const int16_t *audio_tap_ring_ro(const PianoTapHeader *hdr)
{
    return (const int16_t *)(const void *)((const uint8_t *)hdr + PIANO_TAP_HEADER_BYTES);
}

static inline void audio_tap_init(PianoTapHeader *hdr)
{
    uint8_t *raw = (uint8_t *)hdr;
    for (uint32_t i = 0; i < PIANO_TAP_BYTES; ++i) raw[i] = 0;
    hdr->magic = PIANO_TAP_MAGIC;
    hdr->version = PIANO_TAP_VERSION;
    hdr->frames = PIANO_TAP_FRAMES;
    hdr->rate = PIANO_TAP_RATE;
    hdr->gain_q15 = 32767u;
}

static inline uint64_t audio_tap_written(const PianoTapHeader *hdr)
{
    return __atomic_load_n(&hdr->written, __ATOMIC_ACQUIRE);
}

static inline uint32_t audio_tap_channels(const PianoTapHeader *hdr)
{
    return __atomic_load_n(&hdr->channels, __ATOMIC_ACQUIRE);
}

/* Single writer. A mapping may outlive a session. Discarding samples
 * preserves the monotonic frame position and the PTAP v3 memory layout. */
static inline void audio_tap_erase(PianoTapHeader *hdr)
{
    int16_t *ring = audio_tap_ring(hdr);
    for (uint32_t i = 0; i < PIANO_TAP_FRAMES * PIANO_TAP_CHANNELS; ++i)
        __atomic_store_n(&ring[i], 0, __ATOMIC_RELAXED);
}

static inline void audio_tap_discard(PianoTapHeader *hdr)
{
    if (!hdr) return;
    __atomic_add_fetch(&hdr->layout_gen, 1u, __ATOMIC_ACQ_REL);
    audio_tap_erase(hdr);
    __atomic_add_fetch(&hdr->run, 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&hdr->layout_gen, 1u, __ATOMIC_RELEASE);
}

static inline void audio_tap_control(PianoTapHeader *hdr, uint32_t gain_q15, int muted)
{
    if (!hdr) return;
    const int quiet = muted || !gain_q15;
    const int was_quiet = __atomic_load_n(&hdr->muted, __ATOMIC_RELAXED) ||
                          !__atomic_load_n(&hdr->gain_q15, __ATOMIC_RELAXED);
    if (quiet != was_quiet) {
        __atomic_store_n(&hdr->muted, 1u, __ATOMIC_RELEASE);
        audio_tap_discard(hdr);
    }
    __atomic_store_n(&hdr->gain_q15, gain_q15, __ATOMIC_RELEASE);
    __atomic_store_n(&hdr->muted, muted ? 1u : 0u, __ATOMIC_RELEASE);
}

/* Seqlock layout update (single writer): bracket the channel count change with
 * odd/even layout_gen transitions using release semantics and fences so ARM64
 * cores publish the odd marker before mutating channels and finish mutating
 * channels before republishing the even marker. */
static inline void audio_tap_layout(PianoTapHeader *hdr, uint32_t channels)
{
    if (__atomic_load_n(&hdr->channels, __ATOMIC_ACQUIRE) == channels) return;
    const uint32_t next_odd = __atomic_load_n(&hdr->layout_gen, __ATOMIC_ACQUIRE) + 1u;
    __atomic_store_n(&hdr->layout_gen, next_odd, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    if (__atomic_load_n(&hdr->channels, __ATOMIC_RELAXED)) audio_tap_erase(hdr);
    __atomic_store_n(&hdr->channels, channels, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&hdr->layout_gen, next_odd + 1u, __ATOMIC_RELEASE);
}

static inline void audio_tap_commit_samples(PianoTapHeader *hdr, const int16_t *samples,
                                            uint32_t frames, uint32_t channels,
                                            uint32_t gain_q15, int muted, uint32_t now_ms)
{
    if (!hdr || !frames || frames > PIANO_TAP_FRAMES ||
        (channels != 1u && channels != 2u && channels != 4u)) return;
    const int quiet = muted || !gain_q15;
    if (!quiet && !samples) return;
    int16_t *ring = audio_tap_ring(hdr);
    const uint64_t base = __atomic_load_n(&hdr->written, __ATOMIC_RELAXED);
    audio_tap_control(hdr, gain_q15, muted);
    audio_tap_layout(hdr, channels);
    if (channels == 1u) {
        for (uint32_t i = 0; i < frames; ++i)
            __atomic_store_n(&ring[(uint32_t)(base + i) & PIANO_TAP_MASK],
                             quiet ? 0 : samples[i], __ATOMIC_RELAXED);
    } else {
        const uint32_t total = frames * channels;
        const uint32_t start = (uint32_t)(base * channels);
        for (uint32_t i = 0; i < total; ++i)
            __atomic_store_n(&ring[(start + i) & PIANO_TAP_SAMPLE_MASK],
                             quiet ? 0 : samples[i], __ATOMIC_RELAXED);
    }
    __atomic_store_n(&hdr->write_ms, now_ms, __ATOMIC_RELEASE);
    __atomic_store_n(&hdr->periods, __atomic_load_n(&hdr->periods, __ATOMIC_RELAXED) + 1u,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&hdr->written, base + frames, __ATOMIC_RELEASE);
}

static inline void audio_tap_write(PianoTapHeader *hdr, const int16_t *mono, uint32_t frames,
                                   uint32_t gain_q15, int muted, uint32_t now_ms)
{
    audio_tap_commit_samples(hdr, mono, frames, 1u, gain_q15, muted, now_ms);
}

static inline void audio_tap_write2(PianoTapHeader *hdr, const int16_t *pair, uint32_t frames,
                                    uint32_t gain_q15, int muted, uint32_t now_ms)
{
    audio_tap_commit_samples(hdr, pair, frames, 2u, gain_q15, muted, now_ms);
}

static inline void audio_tap_write4(PianoTapHeader *hdr, const int16_t *quad, uint32_t frames,
                                    uint32_t gain_q15, int muted, uint32_t now_ms)
{
    audio_tap_commit_samples(hdr, quad, frames, 4u, gain_q15, muted, now_ms);
}

/* Read frames [from, from + frames) assuming the caller anchored on `channels`.
 * Rejects invalid layouts, undersized output buffers, odd/changed layout_gen,
 * changed channels, or ring overwrite detected after the copy.
 * Returns 1 when the copy is intact and layout-consistent, 0 otherwise. */
static inline int audio_tap_read(const PianoTapHeader *hdr, uint64_t from, int16_t *dst,
                                 uint32_t frames, uint32_t channels, uint32_t dst_cap_samples)
{
    if (!hdr || !dst) return 0;
    if (channels != 1u && channels != 2u && channels != 4u) return 0;
    if (frames > dst_cap_samples / channels) return 0;

    const uint32_t run = __atomic_load_n(&hdr->run, __ATOMIC_ACQUIRE);
    const uint64_t available = audio_tap_written(hdr) - from;
    if (available > PIANO_TAP_FRAMES || frames > available) return 0;
    const uint32_t gen_before = __atomic_load_n(&hdr->layout_gen, __ATOMIC_ACQUIRE);
    if (gen_before & 1u) return 0;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&hdr->channels, __ATOMIC_ACQUIRE) != channels) return 0;

    const int16_t *ring = audio_tap_ring_ro(hdr);
    if (channels == 1u) {
        for (uint32_t i = 0; i < frames; ++i)
            dst[i] = __atomic_load_n(&ring[(uint32_t)(from + i) & PIANO_TAP_MASK], __ATOMIC_RELAXED);
    } else {
        const uint32_t total = frames * channels;
        const uint32_t start = (uint32_t)(from * channels);
        for (uint32_t i = 0; i < total; ++i)
            dst[i] = __atomic_load_n(&ring[(start + i) & PIANO_TAP_SAMPLE_MASK], __ATOMIC_RELAXED);
    }

    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const uint64_t wr_after = audio_tap_written(hdr);
    const uint32_t ch_after = __atomic_load_n(&hdr->channels, __ATOMIC_ACQUIRE);
    const uint32_t gen_after = __atomic_load_n(&hdr->layout_gen, __ATOMIC_ACQUIRE);
    if (wr_after - from > PIANO_TAP_FRAMES || wr_after - from < frames ||
        __atomic_load_n(&hdr->run, __ATOMIC_ACQUIRE) != run) return 0;
    if (ch_after != channels || gen_after != gen_before) return 0;
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif
