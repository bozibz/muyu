/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Real-time-safe noise suppression core for "Mic (noise reduced)".
 *
 * Consumes 48 kHz S16 frames (optionally echo-reduced) from the PTAP v3 ring
 * (AudioTap.h), handles clock-domain drift against the host clock with single-
 * sample slip control, runs 10 ms RNNoise blocks (BSD-3-Clause, xiph/rnnoise
 * v0.1.1), and for interleaved stereo/quad taps applies a dual-mic coherence
 * Wiener gain derived from the first two channels of the current tap.
 *
 * Zero heap allocation, locks, or syscalls inside micns_read().
 */
#ifndef MUYU_MICNS_CORE_H
#define MUYU_MICNS_CORE_H

#include <stdint.h>
#include "AudioTap.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MICNS_BLOCK 480u
#define MICNS_FIFO 16384u
#define MICNS_RESERVE 2400u
#define MICNS_BAND 240u
#define MICNS_SETTLE 128u
#define MICNS_EXCESS 4800u
#define MICNS_MAX_READ 8192u
#define MICNS_SPATIAL_LAGS 32u
#define MICNS_SPATIAL_FLOOR 0.25f

typedef struct DenoiseState DenoiseState;

typedef struct {
    uint64_t reads;
    uint64_t delivered;
    uint64_t startup;
    uint64_t missing;
    uint64_t muted;
    uint64_t blocks;
    uint64_t drops;
    uint64_t repeats;
    uint64_t anchors;
    uint64_t lapped;
    uint64_t excess;
    uint64_t runs;
    uint64_t proc_ticks;
    uint64_t proc_max_ticks;
    uint64_t read_ticks;
    uint64_t read_max_ticks;
    uint64_t first_sound;
    double vad_sum;
    uint64_t prime_written;
    uint32_t prime_target;
    double in_squares;
    double out_squares;
    uint64_t changes;
    uint64_t spatial;
    uint64_t solo;
    uint32_t lag;
} MicNsStats;

typedef struct {
    const PianoTapHeader *tap;
    DenoiseState *st;
    int bypass;
    uint64_t cursor;
    uint32_t run;
    uint32_t channels;
    int anchored;
    int primed;
    int32_t avg;
    int32_t setpoint;
    uint32_t samples;
    float block[MICNS_BLOCK];
    float block1[MICNS_BLOCK];
    uint32_t block_fill;
    uint32_t startup_idle;
    int16_t last;
    int16_t last1;
    int pick;
    float e0;
    float e1;
    float gain;
    int32_t lag;
    float fifo[MICNS_FIFO];
    uint64_t head;
    uint64_t tail;
    MicNsStats s;
    uint64_t (*ticks)(void);
    uint32_t layout_gen;
    int quiet;
} MicNs;

int micns_init(MicNs *m, const PianoTapHeader *tap, int bypass, uint64_t (*ticks)(void));
int micns_start(MicNs *m, const PianoTapHeader *tap);
uint32_t micns_read(MicNs *m, float *out, uint32_t n);
void micns_free(MicNs *m);
uint32_t micns_fill(const MicNs *m);
/* Internal cache contract for the HAL plug-in. No allocation or I/O. */
int micns_current(const MicNs *m);
void micns_flush(MicNs *m);

#ifdef __cplusplus
}
#endif

#endif
