// SPDX-License-Identifier: Apache-2.0
// Finger-touch processing for the NT36532E THP matrix: baseline, delta, peaks, centroid and slot tracking.
// Constants and axis mapping follow xiaomi-sheng-thp (Apache-2.0); see NOTICE. Plain C, no allocation.
#ifndef NVT_TOUCH_CORE_H
#define NVT_TOUCH_CORE_H

#include <stddef.h>
#include <stdint.h>

#define NVT_ROWS                40
#define NVT_COLUMNS             60
#define NVT_NODES               (NVT_ROWS * NVT_COLUMNS)
#define NVT_SUPER_RESOLUTION    10
// Steps below 4 * NVT_FUZZ count as the positional noise of a resting or slow finger (jitter_*),
// in coordinate units (0.1 panel px).
#define NVT_FUZZ                60
// Reported positions are smoothed with an adaptive low-pass (One-Euro) filter: its cutoff starts at
// NVT_MIN_CUTOFF_MHZ for a resting finger and rises smoothly with the finger's smoothed speed:
//   fc = NVT_MIN_CUTOFF_MHZ + speed * NVT_CUTOFF_PER_SPEED / 2 + speed^2 / NVT_CUTOFF_SPEED_SQ_DIV
// (clamped to 1 kHz), so a resting finger stays rock-steady under capacitive centroid noise while slow
// precision drags and fast swipes track immediately without lag. The speed itself is smoothed at
// NVT_SPEED_CUTOFF_MHZ. A smooth quadratic term lets a resting finger stay near 0.3 Hz (noise p2p
// <= 0.5 px on +/-1 px uniform jitter) while a 200 px/s drag lags < 1 px and a 100 px/frame swipe
// peaks around 10.4 px (down from 72.9 px).
// int-271: resting fingers wandered 5 px per frame (24 px at most). int-273: a lock that held a slow
// finger until it was 20 px away reported every slow movement as rests and 20 px jumps (330 unlocks for
// 171 strokes), and swipes that paused rarely opened the switcher.
#define NVT_FRAME_HZ            120
#define NVT_MIN_CUTOFF_MHZ      900
#define NVT_CUTOFF_PER_SPEED    6    // linear mHz per (unit/s), halved (3 mHz per unit/s kills reversal lag)
#define NVT_SPEED_CUTOFF_MHZ    5000
#define NVT_CUTOFF_SPEED_SQ_DIV 260  // quadratic mHz = speed^2 / 260 (C1-smooth, zero resting bleed)
// Fixed-point sub-unit precision for the filtered position accumulator (4096 sub-units per 0.1 px
// coordinate unit, eliminating truncate-toward-zero deadzones even at low resting cutoffs).
#define NVT_FP_SHIFT            12
#define NVT_FP_SCALE            (1LL << NVT_FP_SHIFT)
// The centroid weighs a node by how far it is above this share of its blob's peak (percent),
// so the fringe nodes that come and go with noise do not pull the position around.
#define NVT_CENTROID_FLOOR      30
// Maxima this many nodes apart or closer (rows and columns) are one finger. int-272: 187 unlocks for
// 59 strokes, the lift-off speeds stepped by half a node per frame.
#define NVT_MERGE_SPAN          2
// Frames a tracked finger may go unseen before it counts as lifted (8.3 ms each at 120 Hz).
// The finger is reported where it was meanwhile.
#define NVT_HOLD_FRAMES         1
#define NVT_SLOTS               12
#define NVT_STARTUP_FRAMES      72
// Output axes (short axis follows 40 rows, long axis follows 60 columns), before any display orientation.
// Matches Xiaomi Pad 7 Pro (muyu) o81_nova_csot_thp_config.ini: 3200 x 2136 at 10x super-resolution.
#define NVT_LONG_AXIS_MAX       32000
#define NVT_SHORT_AXIS_MAX      21360

#define NVT_NOISE_THRESHOLD     100
#define NVT_PEAK_THRESHOLD      220
#define NVT_DOWN_THRESHOLD      300
#define NVT_UP_THRESHOLD        220
// S8E fastPeak 0-frame touch-down: crisp first-frame fingertip contacts (>= 700 delta and >= 2 nodes)
// confirm immediately on frame 0 (cutting 8.3 ms tap/scroll lag) while marginal touches & 1-node EMI
// spikes stay at 2-frame confirmation.
#define NVT_FAST_PEAK_THRESHOLD 700
#define NVT_FAST_PEAK_MIN_AREA  2
#define NVT_COORDINATE_REDUCE   25
#define NVT_PALM_MIN_NODES      60
// Frames a recently-canceled palm suppresses new DOWN creation within TRACK_RADIUS of its centre,
// preventing 59<->60 node palm-flap storms without delaying real 1-frame palm rejection.
#define NVT_PALM_COOLDOWN_FRAMES 24
#define NVT_MAX_PALM_GUARDS     NVT_SLOTS
// Global common-mode / EMI spike gate: a real multi-finger gesture (even 8 fingers + palm) occupies
// well under 25% of the 2400-node panel. Frames at or above this threshold (positive or negative) skip
// peak/contact extraction; if sustained for NVT_REBASELINE_FRAMES consecutive frames, the reference is reset.
#define NVT_MAX_ACTIVE_NODES    (NVT_NODES / 4)
#define NVT_REBASELINE_FRAMES   24
// Sustained ghost-touch storm & stuck-baseline suppression (prevents boot uncalibrated/noisy-baseline
// floods from saturating WindowServer's BKHIDDirectTouchEventProcessor):
//   - Sliding 1 s window (120 frames): >= 24 new downs, OR (>= 10 downs && >= 6 palm-cancel transitions),
//     OR >= 12 MAX_PEAKS overflow frames triggers immediate suppression + median re-baseline.
//   - Sustained static-jitter flood: ONLY marginal low-SNR contacts (all active slots peak < NVT_FAST_PEAK_THRESHOLD,
//     with zero solid holds and zero moving slots) jittering within 4 * NVT_FUZZ for >= 240 consecutive frames (2 s)
//     with >= 3 slots, OR a single marginal stuck spot for >= 1800 frames (15 s).
//   - Solid high-SNR stationary holds (1-finger 20s+ video/voice hold or 3-finger hold) and a resting bezel palm
//     while typing never trip the detector.
#define NVT_STORM_WINDOW_FRAMES        120u
#define NVT_STORM_MAX_DOWNS            24u
#define NVT_STORM_COMBO_DOWNS          10u
#define NVT_STORM_COMBO_PALMS          6u
#define NVT_STORM_MAX_OVERFLOWS        12u
#define NVT_STORM_STATIC_SLOTS         3u
#define NVT_STORM_MULTI_JITTER_FRAMES  240u
#define NVT_STORM_SINGLE_JITTER_FRAMES 1800u
// The reference follows the slow drift of the panel: in a frame without a node at the peak threshold
// every node moves 1/NVT_REFERENCE_RATE of the way to its value (nodes near a finger are left alone:
// absorbing its fringe would shift its centroid). A reference taken once at startup drifted far enough
// in ten minutes for maxima above the noise floor to appear all over the panel (int-274: 51765 merges).
#define NVT_REFERENCE_RATE      32

struct nvt_contact {
    int slot;
    int tracking_id;
    int x;           // x along the long axis, 0 .. max-1
    int y;           // y along the short axis, 0 .. max-1
    int peak;
    int area;
    int weight;
};

struct nvt_slot {
    int active;
    int tracking_id;
    int age;
    int x;
    int y;
    int rx;          // the position last reported, after the filter (x, y stay raw: tracking uses them)
    int ry;
    int64_t fx;      // the filtered position, in 1/NVT_FP_SCALE coordinate units
    int64_t fy;
    int64_t vx;      // the smoothed speed, coordinate units per second
    int64_t vy;
    int dx;          // the last raw step per frame: tracking looks for the blob where the finger is heading
    int dy;
    int peak;        // peak delta of the most recent matched/created blob (distinguishes solid holds from marginal noise)
    int missed;      // consecutive frames without a matching blob (held while <= NVT_HOLD_FRAMES)
    int miss_reason; // why the first of those frames had no match (NVT_MISS_*)
};

// Why a tracked finger found no blob: none at all, nearest beyond tracking radius, below up threshold,
// palm-sized, or already taken by another finger.
enum {
    NVT_MISS_NONE,
    NVT_MISS_FAR,
    NVT_MISS_WEAK,
    NVT_MISS_PALM,
    NVT_MISS_TAKEN,
    NVT_MISS_KINDS,
};

struct nvt_palm_guard {
    int active;
    int x;
    int y;
    int frames_left;
};

struct nvt_touch_core {
    int16_t reference[NVT_NODES];
    int have_reference;
    unsigned startup_count;
    int16_t startup[NVT_STARTUP_FRAMES][NVT_NODES];   // collected until the median reference is formed
    // Raw frame-to-frame movement of tracked contacts that moved less than 4 * NVT_FUZZ (a resting or
    // slow finger): frames, summed and largest step per axis, in coordinate units: the noise the filter
    // has to cover. Smoothed: the reported steps of those frames, summed and largest: what is left.
    unsigned long jitter_frames;
    unsigned long jitter_sum;
    int jitter_max;
    unsigned long smoothed_sum;
    int smoothed_max;
    // Maxima folded into a stronger one within NVT_MERGE_SPAN nodes (one finger seen as two peaks).
    unsigned long merges;
    // Most maxima in one frame, frames with more maxima than the table holds (weakest dropped),
    // and frames whose quiet nodes moved the reference.
    unsigned long peaks_max;
    unsigned long peak_overflows;
    unsigned long reference_frames;
    // Global spike / baseline-corruption defense and palm-flap suppression counters.
    unsigned noise_spike_frames;
    unsigned long noise_frames;
    unsigned long rebaselines;
    unsigned long palm_suppressed;
    // S8E fastPeak 0-frame touch-down config (0 = default NVT_FAST_PEAK_THRESHOLD, <0 = disabled, >0 = explicit).
    int fast_peak;
    unsigned long fast_downs;
    // Ghost-touch storm & stuck-baseline detector state and telemetry.
    unsigned storm_window_frames;
    unsigned storm_downs;
    unsigned storm_palms;
    unsigned storm_overflow_frames;
    unsigned storm_multi_jitter_frames;
    unsigned storm_single_jitter_frames;
    unsigned long ghost_storms;
    struct nvt_palm_guard palm_guards[NVT_MAX_PALM_GUARDS];
    // Fingers that went unseen and came back within NVT_HOLD_FRAMES, fingers lifted per miss reason,
    // and frames by type (2 / 4).
    unsigned long holds_bridged;
    unsigned long ends[NVT_MISS_KINDS];
    unsigned long frames_by_type[2];
    struct nvt_slot slots[NVT_SLOTS];
    // Scratch for nvt_touch_process: 19 KB, kept here because kernel threads have 16 KiB stacks
    // (a stack probe in the function prologue faulted on hardware when these were locals).
    int delta[NVT_NODES];
    int label[NVT_NODES];
    // Largest positive node delta observed on the most recent processed frame.
    int last_max_delta;
};

#define NVT_FRAME_TYPE_BASELINE 2u
#define NVT_FRAME_TYPE_DIFF_ALT 3u
#define NVT_FRAME_TYPE_DIFF     4u

void nvt_touch_reset(struct nvt_touch_core *core);
void nvt_touch_clear_slots(struct nvt_touch_core *core);
void nvt_touch_set_fast_peak(struct nvt_touch_core *core, int fast_peak);
// Feed one touch matrix (row-major, 40x60 int16). Returns the number of visible contacts written to
// out[0..max) (-1 while the startup baseline is still being collected). frame_type 2 = baseline frame.
// dt_us is the elapsed time in microseconds since the previous frame (0 defaults to 1000000 / NVT_FRAME_HZ).
int nvt_touch_process_dt(struct nvt_touch_core *core, const int16_t *matrix, unsigned frame_type,
                         unsigned dt_us, struct nvt_contact *out, int max);
int nvt_touch_process(struct nvt_touch_core *core, const int16_t *matrix, unsigned frame_type,
                      struct nvt_contact *out, int max);
// Edge compensation applied to a raw centroid coordinate.
int nvt_touch_map_edge_axis(int value, int maximum, int low_edge_bias);
// Row/column centre tables (before super resolution).
int nvt_touch_row_center(int row);
int nvt_touch_column_center(int column);

#endif
