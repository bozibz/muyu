/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The rule of every DSP exchange of PianoAudio ( 10.1: the DSP also runs the charger firmware and nothing restarts
 * it natively): one command at a time, each answer checked; at the first error (an answer with a non-zero status, a missing answer, the
 * DSP going down, the owner's abort, e.g. its watchdog) the steps already done are undone in reverse order, and the amplifiers are
 * powered down whatever else fails. Steps are DSP commands (a packet builder and the answer it waits for) or local actions the owner
 * runs (the amplifiers' power). Then the speaker plan of piano built from it, and the period pump of a running stream.
 * Pure logic, new code for PianoAudio: no I/O, no clock, no waits; the owner sends what ar_seq_next returns, feeds back the packets
 * that arrive and its timer, and runs the steps' local actions through the callbacks. */
#ifndef PIANO_AUDIO_SEQUENCE_H
#define PIANO_AUDIO_SEQUENCE_H
#include <stdint.h>
#include "PianoAudioReach.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct ArSeq ArSeq;
/* A DSP command: writes the packet (token given) and returns its size, 0 when it cannot be built. */
typedef uint32_t (*ArBuild)(const ArSeq *s, uint8_t *out, uint32_t capacity, uint32_t token);
/* A local action: 0 done, else an error. */
typedef int (*ArLocal)(const ArSeq *s);
enum {ArLocalPending = -0x4152};

typedef struct {
    const char *name;
    ArBuild build;           /* a DSP command, or null for a local action */
    uint32_t opcode;         /* the command's opcode (what a basic result names) */
    int answer;              /* the answer that completes it: ArBasicResult, ArMapped, ArPrmDone or ArFrameworkState */
    ArLocal local;           /* the local action when build is null */
    ArBuild undo;            /* how it is undone: a DSP command, or null */
    uint32_t undo_opcode;
    int undo_answer;
    ArLocal undo_local;      /* or a local action, or nothing to undo */
    int prm;                 /* a PRM request: sent from, and answered to, the PRM port */
} ArStep;

enum {ArSeqIdle, ArSeqWaiting, ArSeqUp, ArSeqUnwinding, ArSeqDown, ArSeqFailed};
enum {ArSeqOk = 0, ArSeqErrStatus = 1, ArSeqErrTimeout = 2, ArSeqErrBuild = 3, ArSeqErrLocal = 4, ArSeqErrAbort = 5,
      ArSeqErrDspDown = 6, ArSeqErrAnswer = 7};
enum {ArSeqIgnored = 0, ArSeqAdvanced = 1, ArSeqError = 2};

struct ArSeq {
    const ArStep *steps;
    unsigned count;
    uint32_t port;           /* our GPR port for APM commands (their answers come back to it) */
    uint32_t prm_port;       /* and for PRM requests (a step with prm set) */
    uint32_t token_base;     /* step i's token: base + i; its undo's: base + 0x100 + i */
    void *context;           /* the owner's (the builders and local actions read it) */
    uint32_t handle;         /* the MEM_MAP handle, from the ArMapped answer (0: none) */
    int state, error, failed_step;
    unsigned done;           /* steps completed, forward */
    unsigned undo_next;      /* while unwinding: steps [0, undo_next) are still to undo */
    int dsp_down;            /* unwinding without the DSP: only local undos run */
    int timed_out_step;      /* the forward step that may have half run (no answer, a failed local action): undone too, or -1 */
    uint32_t pending_token, pending_opcode, pending_port, pending_remote;
    int pending_answer, pending_undo, local_pending;
    uint32_t last_status, last_opcode;   /* of the last answer */
    uint32_t error_status;               /* the status of the answer that failed the sequence */
    unsigned answers, ignored, timeouts, undo_errors, locals;
    /* Both streams have stable plans of at most 32 steps. Preserve which
     * undos need confirmation, so a retry never unmaps a released handle. */
    uint32_t failed_undos, retry_undos;
    int unknown_mapping;
};

void ar_seq_init(ArSeq *s, const ArStep *steps, unsigned count, uint32_t port, uint32_t prm_port, uint32_t token_base, void *context);
/* Runs local steps inline and returns the next packet to send (the sequence then waits for its answer), or 0: waiting, up, down or
 * failed. Call again after every receive/timeout/abort/stop. */
uint32_t ar_seq_next(ArSeq *s, uint8_t *out, uint32_t capacity);
/* A packet from the channel: ArSeqIgnored (not the awaited answer), ArSeqAdvanced, or ArSeqError (the sequence now unwinds). */
int ar_seq_receive(ArSeq *s, const uint8_t *in, uint32_t length);
/* The owner's answer timer ran out for the packet in flight. */
void ar_seq_timeout(ArSeq *s);
/* The transport never accepted the request. Unlike an answer timeout, a
 * rejected forward request has no side effect to unwind. */
void ar_seq_not_sent(ArSeq *s);
/* Stop now with an error (ArSeqErrAbort, ArSeqErrDspDown...): unwind what was done; dsp_down: skip the DSP commands (the amplifiers'
 * local undo still runs). From up, waiting or unwinding; a no-op when down or failed. */
void ar_seq_abort(ArSeq *s, int error, int dsp_down);
/* The normal stop of a sequence that is up: everything undone in reverse order, then down. */
void ar_seq_stop(ArSeq *s);
/* Unwind an unconfirmed prior graph using its full step list and optional MEM_MAP handle. */
void ar_seq_init_cleanup(ArSeq *s, const ArStep *steps, unsigned count, uint32_t port, uint32_t prm_port,
                         uint32_t token_base, void *context, uint32_t handle);
const char *ar_seq_step_name(const ArSeq *s, int step);

/* ---- piano's speaker plan: the TDM bit clock (PRM), the device graph (LOG, MFC, TDM sink) and the stream graph (WR_SH, DEC, CNV,
 * LOG) opened and configured, the period buffer mapped, both prepared and started, then the amplifiers powered up with the bit clock
 * running; undone in reverse (the amplifiers first, while the clock still runs). */
typedef struct {
    ArTdm tdm;
    ArFormat stream;         /* what the kernel writes: 48000, 16, 4 (FL FR LS RS) */
    ArFormat slots;          /* the TDM slots: 48000, 32, 4 */
    uint64_t buffer_phys;    /* the period buffer: physical address (below 4 GiB, 4 KiB aligned) and size; mapped for the DSP as */
    uint32_t buffer_bytes;   /* ar_dsp_address(buffer_phys, stream_id) */
    uint32_t stream_id;      /* the DSP's SMMU stream for PCM buffers: 0x1001 */
    void *owner;
    int (*amps_on)(void *owner);    /* start the four amplifiers (the bit clock runs); 0 or an error */
    int (*amps_off)(void *owner);   /* shut them down; must not fail silently: its error is counted, never stops the unwinding */
} ArSpeakerPlan;
/* The speaker plan's steps (static, ArSpeakerPlan as the sequence's context) and their number. */
const ArStep *ar_speaker_steps(unsigned *count);
const ArStep *ar_speaker_steps_held(int clock_already_on, int keep_clock_on, unsigned *count);
void ar_speaker_defaults(ArSpeakerPlan *p);

/* ---- level 4: the LPASS clocks are the DSP's resources (PRM), requested and released through the sequencer (no context needed):
 *   the TDM bit clock alone: SEC_TDM_IBIT 0x202 at 6.144 MHz, attribute 1; released by its undo
 *   the VA macro's: the LPASS macro vote (hardware core 1), the digital codec vote (2), its mclk (TX core mclk 0x30c, 19.2 MHz,
 *   attribute 1), in the order Ubuntu's VA macro enables them; released in reverse */
const ArStep *ar_clock_steps(unsigned *count);
const ArStep *ar_va_steps(unsigned *count);
/* duplex-hold1 (2026-11-21, private DUPLEX-VOTES.txt): the VA clocks held for both live paths by a plan of their own. mask: the
 * shared prefix that plan holds, AR_HOLD_VOTES (the two votes) or AR_HOLD_VOTES | AR_HOLD_MCLK (the votes and the mclk), in
 * ar_va_steps' order; null and 0 steps for any other mask. */
#define AR_HOLD_VOTES 1u
#define AR_HOLD_MCLK 2u
int ar_hold_valid(int mask);   /* 1 for 0, AR_HOLD_VOTES or AR_HOLD_VOTES | AR_HOLD_MCLK */
const ArStep *ar_va_hold_steps(unsigned mask, unsigned *count);

/* ---- the microphone plan: the VA clocks (as ar_va_steps), the mic device graph (VA TX0 codec DMA, logger) and the capture stream
 * (logger, MFC, converter, encoder, RD_SH) opened and configured, the capture buffer mapped, both prepared, both started; undone in
 * reverse. Level 6 runs it up to `prepared` steps (open and prepare, no start); level 10 runs it all. */
typedef struct {
    ArFormat device;         /* VA TX0: 48000, 16, 2 (Ubuntu's topology) */
    ArFormat stream;         /* what the kernel reads: 48000, 16, 2 */
    uint32_t channel_mask;   /* VA TX0's codec DMA channels: 0x3 (DEC0, DEC1) */
    uint64_t buffer_phys;    /* the capture buffer: below 4 GiB, 4 KiB aligned */
    uint32_t buffer_bytes;
    uint32_t stream_id;      /* 0x1001 */
    /* Level 10 (ar_mic_live_steps): the VA macro's DMIC path (the decimators, the DMIC clocks, the LPI DMIC pins) set up while the
     * PRM votes and the mclk hold, after both graphs are prepared and before they start; undone after they stopped. 0 or an
     * error; null: nothing to do. */
    void *owner;
    int (*va_on)(void *owner);
    int (*va_off)(void *owner);
} ArMicPlan;
const ArStep *ar_mic_steps(unsigned *count, unsigned *prepared);
/* Level 10's capture plan: ar_mic_steps' fourteen commands with the VA macro's DMIC path (va_on / va_off, a local step) between
 * "prepare capture" and "start mic device". */
const ArStep *ar_mic_live_steps(unsigned *count);
/* The same plan without the prefix a duplex-hold plan holds (ar_va_hold_steps' mask): the mclk alone first (AR_HOLD_VOTES), or
 * no PRM step at all (AR_HOLD_VOTES | AR_HOLD_MCLK); mask 0 is ar_mic_live_steps. Null and 0 steps for an invalid mask. */
const ArStep *ar_mic_live_steps_held(unsigned mask, unsigned *count);
void ar_mic_defaults(ArMicPlan *p);
/* The host runs SoundWire/codec setup between the clock and graph sequences. */
const ArStep *ar_capture_clock_steps(unsigned *count);
const ArStep *ar_capture_graph_steps(unsigned *count);

/* ---- the period pump: a running stream keeps up to `depth` periods queued at the DSP, each slot of the mapped buffer written by the
 * owner before its WRITE goes out, refilled as WRITE_DONE returns it. A WRITE_DONE with an error, for an unknown slot, or a period out
 * longer than late_ms is an error: the owner then zeroes, aborts the sequence and powers the amplifiers down.
 * The capture pump (level 10) is the same with READs of empty slots to the capture stream's RD_SH module, answered by READ_DONE with
 * the bytes the DSP filled (data_bytes from offset into the slot); the owner copies them out before the slot goes out again. */
#define AR_PUMP_MAX_SLOTS 16u
typedef struct {
    uint64_t base;           /* the buffer's DSP address */
    uint32_t handle, port, token_base;
    uint32_t slots, period_bytes, depth, late_ms;
    int capture;             /* READs (the capture stream) instead of WRITEs */
    uint32_t next;           /* the slot the next WRITE uses */
    uint32_t in_flight;
    uint32_t sent_ms[AR_PUMP_MAX_SLOTS];
    uint32_t ticket[AR_PUMP_MAX_SLOTS];  /* only valid while busy, unique per request */
    uint8_t busy[AR_PUMP_MAX_SLOTS];
    uint32_t last_slot;      /* the slot of the last period returned */
    uint32_t sent, returned, errors, late, stale, last_status;
    uint32_t bad_origin, bad_alignment, bad_range, short_returns, zero_returns;
    uint32_t min_bytes, max_bytes, min_offset, max_offset;
    uint64_t returned_bytes;
} ArPump;
/* 0, or -1 for a geometry that does not fit (slots 2..16, depth 1..slots, period > 0). */
int ar_pump_init(ArPump *p, uint64_t base, uint32_t handle, uint32_t port, uint32_t slots, uint32_t period_bytes, uint32_t depth,
                 uint32_t late_ms);
/* The capture pump: the same geometry, READs (tokens from 0x5000). */
int ar_pump_init_capture(ArPump *p, uint64_t base, uint32_t handle, uint32_t port, uint32_t slots, uint32_t period_bytes, uint32_t depth,
                         uint32_t late_ms);
/* The slot the owner fills next, or -1 when `depth` periods are in flight (or that slot is still the DSP's). */
int ar_pump_free_slot(const ArPump *p);
/* Advance the opaque GPR token independently of DMA slot reuse. Preserve the
 * stream's high nibble. Keep this cursor across opens and recovery attempts. */
static inline uint32_t ar_pump_next_token(const ArPump *p)
{
    return (p->token_base & 0xf0000000u) | ((p->token_base + p->sent) & 0x0fffffffu);
}
/* At most one locally staged command. Use only before GLINK accepts it. */
static inline uint32_t ar_pump_staged_slot(const ArPump *p)
{
    return p->next ? p->next - 1u : p->slots - 1u;
}
static inline void ar_pump_cancel_staged(ArPump *p)
{
    if (!p->slots || !p->in_flight) return;
    const unsigned slot = ar_pump_staged_slot(p);
    if (p->busy[slot]) {
        p->busy[slot] = 0;
        --p->in_flight;
    }
}
/* The WRITE (the capture pump: the READ) for that slot, stamped now_ms; returns its size or 0. */
uint32_t ar_pump_write(ArPump *p, uint8_t *out, uint32_t capacity, uint32_t now_ms);
/* A parsed answer: 1 a period returned (its slot in last_slot), 0 unrelated/expired ticket, -1 an error (bad status, wrong active slot;
 * a capture's READ_DONE that claims more bytes than its slot holds). */
int ar_pump_done(ArPump *p, const ArAnswer *a);
/* -1 when a period has been out more than late_ms at now_ms, else 0. */
int ar_pump_check(ArPump *p, uint32_t now_ms);

#ifdef __cplusplus
}
#endif
#endif
