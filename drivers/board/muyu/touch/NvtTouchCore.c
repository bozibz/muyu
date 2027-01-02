// SPDX-License-Identifier: Apache-2.0
// See NvtTouchCore.h and NOTICE. Simplified finger-only reimplementation.
#include "NvtTouchCore.h"
#include <limits.h>
#include <string.h>

// Exact Xiaomi Pad 7 Pro (muyu) node centres from /odm/firmware/o81_nova_csot_thp_config.ini:
// 40 rows across 2136 px (default_mapping_x) and 60 columns across 3200 px (default_mapping_y).
static const int kRowMap[NVT_ROWS] = {
    27, 81, 135, 189, 243, 297, 351, 405, 458, 511,
    564, 617, 670, 723, 776, 829, 882, 935, 988, 1041,
    1094, 1147, 1200, 1253, 1306, 1359, 1412, 1465, 1518, 1571,
    1624, 1677, 1731, 1785, 1839, 1893, 1947, 2001, 2055, 2109,
};

static const int kColumnMap[NVT_COLUMNS] = {
    27, 81, 135, 189, 243, 297, 351, 405, 459, 513,
    566, 619, 672, 725, 778, 831, 884, 937, 990, 1043,
    1096, 1149, 1202, 1255, 1308, 1361, 1414, 1467, 1520, 1573,
    1626, 1679, 1732, 1785, 1838, 1891, 1944, 1997, 2050, 2103,
    2156, 2209, 2262, 2315, 2368, 2421, 2474, 2527, 2580, 2633,
    2687, 2741, 2795, 2849, 2903, 2957, 3011, 3065, 3119, 3173,
};

#define AXIS_BASE       2700
#define AXIS_EDGE       600
#define AXIS_GAIN       4350
#define MAX_PEAKS       24
// 2000 units: about 20% of the short axis per frame is far.
#define TRACK_RADIUS    (NVT_SUPER_RESOLUTION * 50 * 4)

struct peak {
    int index;
    int value;
};

struct blob {
    long sum_w;
    long sum_row;
    long sum_col;
    int peak;
    int area;
    int label;
};

struct palm_blob {
    int x;
    int y;
    int area;
};

int nvt_touch_row_center(int row)
{
    return (row >= 0 && row < NVT_ROWS) ? kRowMap[row] : 0;
}

int nvt_touch_column_center(int column)
{
    return (column >= 0 && column < NVT_COLUMNS) ? kColumnMap[column] : 0;
}

int nvt_touch_map_edge_axis(int value, int maximum, int low_edge_bias)
{
    if (value < AXIS_EDGE) {
        int mapped = AXIS_GAIN * (AXIS_EDGE - value) / AXIS_BASE;
        if (mapped > AXIS_EDGE - 1) {
            mapped = AXIS_EDGE - 1;
        }
        return AXIS_EDGE - mapped - (low_edge_bias ? 1 : 0);
    }
    int edge_start = maximum - AXIS_EDGE;
    if (value > edge_start) {
        int mapped = AXIS_GAIN * (value - edge_start) / AXIS_BASE;
        if (mapped > AXIS_EDGE - 1) {
            mapped = AXIS_EDGE - 1;
        }
        return edge_start + mapped;
    }
    return value;
}

void nvt_touch_reset(struct nvt_touch_core *core)
{
    memset(core, 0, sizeof(*core));
}

void nvt_touch_set_fast_peak(struct nvt_touch_core *core, int fast_peak)
{
    if (core) {
        core->fast_peak = fast_peak;
    }
}

static int effective_fast_peak(const struct nvt_touch_core *core)
{
    if (core->fast_peak < 0) {
        return 0;
    }
    return core->fast_peak > 0 ? core->fast_peak : NVT_FAST_PEAK_THRESHOLD;
}

static void reset_storm_state(struct nvt_touch_core *core)
{
    core->storm_window_frames = 0u;
    core->storm_downs = 0u;
    core->storm_palms = 0u;
    core->storm_overflow_frames = 0u;
    core->storm_multi_jitter_frames = 0u;
    core->storm_single_jitter_frames = 0u;
}

static void trigger_rebaseline(struct nvt_touch_core *core, int is_ghost_storm)
{
    core->have_reference = 0;
    core->startup_count = 0;
    core->noise_spike_frames = 0;
    reset_storm_state(core);
    nvt_touch_clear_slots(core);
    ++core->rebaselines;
    if (is_ghost_storm) {
        ++core->ghost_storms;
    }
}

void nvt_touch_clear_slots(struct nvt_touch_core *core)
{
    memset(core->slots, 0, sizeof(core->slots));
    memset(core->palm_guards, 0, sizeof(core->palm_guards));
}

static void record_palm_guard(struct nvt_touch_core *core, int x, int y)
{
    const long r2 = (long)TRACK_RADIUS * TRACK_RADIUS;
    int free_idx = -1;
    int oldest_idx = 0;
    for (int i = 0; i < NVT_MAX_PALM_GUARDS; ++i) {
        struct nvt_palm_guard *g = &core->palm_guards[i];
        if (!g->active) {
            if (free_idx < 0) {
                free_idx = i;
            }
            continue;
        }
        const long dx = (long)x - g->x;
        const long dy = (long)y - g->y;
        if (dx * dx + dy * dy <= r2) {
            g->x = x;
            g->y = y;
            g->frames_left = NVT_PALM_COOLDOWN_FRAMES;
            return;
        }
        if (g->frames_left < core->palm_guards[oldest_idx].frames_left) {
            oldest_idx = i;
        }
    }
    const int idx = free_idx >= 0 ? free_idx : oldest_idx;
    core->palm_guards[idx].active = 1;
    core->palm_guards[idx].x = x;
    core->palm_guards[idx].y = y;
    core->palm_guards[idx].frames_left = NVT_PALM_COOLDOWN_FRAMES;
}

static void tick_palm_guards(struct nvt_touch_core *core)
{
    for (int i = 0; i < NVT_MAX_PALM_GUARDS; ++i) {
        struct nvt_palm_guard *g = &core->palm_guards[i];
        if (!g->active) {
            continue;
        }
        if (g->frames_left > 0) {
            --g->frames_left;
        }
        if (g->frames_left <= 0) {
            g->active = 0;
        }
    }
}

static int near_palm_guard(const struct nvt_touch_core *core, int x, int y)
{
    const long r2 = (long)TRACK_RADIUS * TRACK_RADIUS;
    for (int i = 0; i < NVT_MAX_PALM_GUARDS; ++i) {
        const struct nvt_palm_guard *g = &core->palm_guards[i];
        if (!g->active || g->frames_left <= 0) {
            continue;
        }
        const long dx = (long)x - g->x;
        const long dy = (long)y - g->y;
        if (dx * dx + dy * dy <= r2) {
            return 1;
        }
    }
    return 0;
}

// The lowest identifier no active slot holds, 1..NVT_SLOTS. The identifier is the contact's path index
// upstream, and backboardd drops every path whose index reaches its path limit (int-267: after about
// 33 strokes no touch reached SpringBoard), so identifiers are reused once their finger is up instead of
// counting up for the whole boot.
static int free_tracking_id(const struct nvt_touch_core *core)
{
    for (int id = 1; id <= NVT_SLOTS; ++id) {
        int taken = 0;
        for (int s = 0; s < NVT_SLOTS && !taken; ++s) {
            taken = core->slots[s].active && core->slots[s].tracking_id == id;
        }
        if (!taken) {
            return id;
        }
    }
    return NVT_SLOTS;
}

static unsigned clamp_dt_us(unsigned dt_us)
{
    if (dt_us == 0u) {
        return 1000000u / NVT_FRAME_HZ;
    }
    if (dt_us < 2000u) {
        return 2000u;
    }
    if (dt_us > 50000u) {
        return 50000u;
    }
    return dt_us;
}

static int64_t div_round_nearest(int64_t num, int64_t den)
{
    if (num >= 0) {
        return (num + den / 2) / den;
    }
    return -((-num + den / 2) / den);
}

// Smoothing factor (1/65536) of a first-order low-pass filter with this cutoff, sampled at dt_us:
// w / (1 + w), w = 2 pi fc * dt. Cutoff is clamped to [0, 1000000] mHz (1 kHz) so w cannot overflow
// and alpha stays in [0, 65536] (guaranteeing zero overshoot on any dt_us jump).
static int64_t filter_alpha(int64_t cutoff_mhz, unsigned dt_us)
{
    if (cutoff_mhz <= 0) {
        return 0;
    }
    if (cutoff_mhz > 1000000LL) {
        cutoff_mhz = 1000000LL;
    }
    const int64_t w = (cutoff_mhz * 411775LL / 1000LL) * (int64_t)dt_us / 1000000LL;   // 2 pi * 65536 = 411775
    return w * 65536LL / (65536LL + w);
}

// The reported position of a tracked finger for its raw one: an adaptive low-pass filter whose cutoff
// follows the finger's smoothed speed (NvtTouchCore.h). It is continuous: no movement is held back and
// released in one step. Uses 1/NVT_FP_SCALE fixed-point accumulators with symmetric round-to-nearest
// division so there is no truncate-toward-zero deadzone in either direction. A frame whose blob is
// below the down threshold (a finger lifting off, or barely touching) moves nothing: its centroid is
// the least reliable, and the last frames before a lift otherwise give the lift-off a fake velocity.
static void follow(struct nvt_slot *slot, int x, int y, int weak, unsigned dt_us)
{
    const int64_t target_x = (int64_t)x * NVT_FP_SCALE;
    const int64_t target_y = (int64_t)y * NVT_FP_SCALE;
    const int64_t err_x = target_x - slot->fx;
    const int64_t err_y = target_y - slot->fy;
    if (weak) {
        // Track gently at the minimum cutoff instead of hard-freezing so TouchNative byte
        // deduplication does not drop a 16.6 ms hole during light contact while avoiding
        // lift-off velocity spikes.
        const int64_t weak_alpha = filter_alpha(NVT_MIN_CUTOFF_MHZ, dt_us) / 2;
        if (weak_alpha > 0) {
            slot->fx += div_round_nearest(err_x * weak_alpha, 65536LL);
            slot->fy += div_round_nearest(err_y * weak_alpha, 65536LL);
            slot->rx = (int)div_round_nearest(slot->fx, NVT_FP_SCALE);
            slot->ry = (int)div_round_nearest(slot->fy, NVT_FP_SCALE);
        }
        return;
    }
    const int64_t sx = div_round_nearest(err_x * 1000000LL, NVT_FP_SCALE * (int64_t)dt_us);
    const int64_t sy = div_round_nearest(err_y * 1000000LL, NVT_FP_SCALE * (int64_t)dt_us);
    const int64_t speed_alpha = filter_alpha(NVT_SPEED_CUTOFF_MHZ, dt_us);
    slot->vx += div_round_nearest((sx - slot->vx) * speed_alpha, 65536LL);
    slot->vy += div_round_nearest((sy - slot->vy) * speed_alpha, 65536LL);
    const int64_t speed = (slot->vx < 0 ? -slot->vx : slot->vx) + (slot->vy < 0 ? -slot->vy : slot->vy);
    const int64_t speed_q = speed > 1000000LL ? 1000000LL : speed;
    const int64_t cutoff_mhz = NVT_MIN_CUTOFF_MHZ +
                               div_round_nearest(speed * NVT_CUTOFF_PER_SPEED, 2LL) +
                               (speed_q * speed_q) / NVT_CUTOFF_SPEED_SQ_DIV;
    const int64_t alpha = filter_alpha(cutoff_mhz, dt_us);
    slot->fx += div_round_nearest(err_x * alpha, 65536LL);
    slot->fy += div_round_nearest(err_y * alpha, 65536LL);
    slot->rx = (int)div_round_nearest(slot->fx, NVT_FP_SCALE);
    slot->ry = (int)div_round_nearest(slot->fy, NVT_FP_SCALE);
}

// The reason a tracked finger at (x, y) matched none of this frame's blobs, judged by nearest blob of any kind.
static int miss_reason(const struct nvt_slot *slot, const struct nvt_contact *found, const int *used, int nfound,
                       const struct palm_blob *palms, int npalms, int *out_palm_area)
{
    long best = -1;
    int reason = NVT_MISS_NONE;
    int best_palm_area = 0;
    for (int c = 0; c < nfound; ++c) {
        const long dx = found[c].x - slot->x;
        const long dy = found[c].y - slot->y;
        const long d = dx * dx + dy * dy;
        if (best >= 0 && d >= best) {
            continue;
        }
        best = d;
        reason = used[c] ? NVT_MISS_TAKEN :
                 found[c].peak < NVT_UP_THRESHOLD ? NVT_MISS_WEAK : NVT_MISS_FAR;
    }
    for (int p = 0; p < npalms; ++p) {
        const long dx = palms[p].x - slot->x;
        const long dy = palms[p].y - slot->y;
        const long d = dx * dx + dy * dy;
        if (best < 0 || d < best) {
            best = d;
            reason = NVT_MISS_PALM;
            best_palm_area = palms[p].area;
        }
    }
    if (best > (long)TRACK_RADIUS * TRACK_RADIUS && reason != NVT_MISS_NONE) {
        reason = NVT_MISS_FAR;
    }
    if (out_palm_area) {
        *out_palm_area = (reason == NVT_MISS_PALM) ? best_palm_area : 0;
    }
    return reason;
}

// The cost of giving a finger blob j (j >= nfound: no blob): the squared distance from where the finger
// is heading, the radius squared for no blob, more than that for a blob out of reach or too weak.
static long track_cost(const struct nvt_slot *slot, const struct nvt_contact *found, int nfound, int j)
{
    const long r2 = (long)TRACK_RADIUS * TRACK_RADIUS;
    if (j >= nfound) {
        return r2;
    }
    if (found[j].peak < NVT_UP_THRESHOLD) {
        return 4 * r2;
    }
    const long px = slot->x + (long)slot->dx * (slot->missed + 1);
    const long py = slot->y + (long)slot->dy * (slot->missed + 1);
    const long dx = found[j].x - px;
    const long dy = found[j].y - py;
    const long d = dx * dx + dy * dy;
    return d <= r2 ? d : 4 * r2;
}

// Least-cost assignment of active fingers (rows) to blobs plus one "no blob" column per finger
// (Hungarian method with potentials, O(rows^2 * columns)); match[slot] gets the blob or -1.
static void assign_tracks(const struct nvt_touch_core *core, const struct nvt_contact *found, int nfound, int *match)
{
    enum { COLUMNS = MAX_PEAKS + NVT_SLOTS };
    int rows[NVT_SLOTS + 1];
    int n = 0;
    for (int s = 0; s < NVT_SLOTS; ++s) {
        match[s] = -1;
        if (core->slots[s].active) {
            rows[++n] = s;
        }
    }
    if (!n) {
        return;
    }
    const int m = nfound + n;
    long u[NVT_SLOTS + 1] = {0};
    long v[COLUMNS + 1] = {0};
    long minv[COLUMNS + 1];
    int p[COLUMNS + 1] = {0};
    int way[COLUMNS + 1] = {0};
    char used[COLUMNS + 1];
    for (int i = 1; i <= n; ++i) {
        p[0] = i;
        int j0 = 0;
        for (int j = 0; j <= m; ++j) {
            minv[j] = LONG_MAX;
            used[j] = 0;
        }
        do {
            used[j0] = 1;
            const int i0 = p[j0];
            long delta = LONG_MAX;
            int j1 = 0;
            for (int j = 1; j <= m; ++j) {
                if (used[j]) {
                    continue;
                }
                const long cur = track_cost(&core->slots[rows[i0]], found, nfound, j - 1) - u[i0] - v[j];
                if (cur < minv[j]) {
                    minv[j] = cur;
                    way[j] = j0;
                }
                if (minv[j] < delta) {
                    delta = minv[j];
                    j1 = j;
                }
            }
            for (int j = 0; j <= m; ++j) {
                if (used[j]) {
                    u[p[j]] += delta;
                    v[j] -= delta;
                } else {
                    minv[j] -= delta;
                }
            }
            j0 = j1;
        } while (p[j0]);
        do {
            const int j1 = way[j0];
            p[j0] = p[j1];
            j0 = j1;
        } while (j0);
    }
    const long r2 = (long)TRACK_RADIUS * TRACK_RADIUS;
    for (int j = 1; j <= nfound; ++j) {
        if (!p[j]) {
            continue;
        }
        const int s = rows[p[j]];
        if (track_cost(&core->slots[s], found, nfound, j - 1) <= r2) {
            match[s] = j - 1;
        }
    }
}

static void sort_i16(int16_t *v, unsigned n)
{
    for (unsigned i = 1; i < n; ++i) {
        int16_t x = v[i];
        unsigned j = i;
        while (j > 0 && v[j - 1] > x) {
            v[j] = v[j - 1];
            --j;
        }
        v[j] = x;
    }
}

static void form_reference(struct nvt_touch_core *core)
{
    int16_t column[NVT_STARTUP_FRAMES];
    for (unsigned node = 0; node < NVT_NODES; ++node) {
        for (unsigned s = 0; s < NVT_STARTUP_FRAMES; ++s) {
            column[s] = core->startup[s][node];
        }
        sort_i16(column, NVT_STARTUP_FRAMES);
        core->reference[node] =
            (int16_t)(((int)column[NVT_STARTUP_FRAMES / 2 - 1] + (int)column[NVT_STARTUP_FRAMES / 2]) / 2);
    }
    core->have_reference = 1;
    core->startup_count = 0;
}

static int delta_at(const int16_t *m, const int16_t *ref, int index)
{
    return (int)m[index] - (int)ref[index];
}

// Slow reference drift: in a frame without a finger the quiet nodes move the reference a step towards
// their value (NvtTouchCore.h).
static void update_reference_drift(struct nvt_touch_core *core)
{
    const int *delta = core->delta;
    int touched = 0;
    for (int i = 0; i < NVT_NODES && !touched; ++i) {
        touched = delta[i] >= NVT_PEAK_THRESHOLD;
    }
    if (touched) {
        return;
    }
    for (int i = 0; i < NVT_NODES; ++i) {
        const int step = delta[i] / NVT_REFERENCE_RATE;
        const int nudge = step ? step : (delta[i] > 0 ? 1 : (delta[i] < 0 ? -1 : 0));
        core->reference[i] = (int16_t)(core->reference[i] + nudge);
    }
    ++core->reference_frames;
}

// Steepest-ascent labelling: every node above the noise floor flows to the local maximum above it,
// dropping the weakest peak on overflow and folding close peaks within NVT_MERGE_SPAN.
static __attribute__((noinline)) void find_and_merge_peaks(struct nvt_touch_core *core, struct peak *peaks, int *out_npeaks)
{
    const int *delta = core->delta;
    int *label = core->label;
    int npeaks = 0;
    int overflow = 0;
    int replaced[MAX_PEAKS];
    for (int i = 0; i < NVT_NODES; ++i) {
        label[i] = -1;
    }
    for (int i = 0; i < NVT_NODES; ++i) {
        if (delta[i] < NVT_NOISE_THRESHOLD) {
            continue;
        }
        int cur = i;
        for (;;) {
            int best = cur;
            int bv = delta[cur];
            int r = cur / NVT_COLUMNS;
            int c = cur % NVT_COLUMNS;
            for (int dr = -1; dr <= 1; ++dr) {
                for (int dc = -1; dc <= 1; ++dc) {
                    if (!dr && !dc) {
                        continue;
                    }
                    int rr = r + dr;
                    int cc = c + dc;
                    if (rr < 0 || rr >= NVT_ROWS || cc < 0 || cc >= NVT_COLUMNS) {
                        continue;
                    }
                    int n = rr * NVT_COLUMNS + cc;
                    if (delta[n] > bv || (delta[n] == bv && n > best && delta[n] > delta[cur])) {
                        bv = delta[n];
                        best = n;
                    }
                }
            }
            if (best == cur) {
                break;
            }
            cur = best;
        }
        // cur is a local maximum; register it as a peak the first time we see it. A full table drops
        // its weakest maximum for a stronger one (the nodes already labelled with it are cleared below),
        // so a finger is never lost to a crowd of faint maxima.
        int found = -1;
        for (int p = 0; p < npeaks; ++p) {
            if (peaks[p].index == cur) {
                found = p;
                break;
            }
        }
        if (found < 0) {
            if (npeaks == MAX_PEAKS) {
                overflow = 1;
                int weakest = 0;
                for (int p = 1; p < npeaks; ++p) {
                    if (peaks[p].value < peaks[weakest].value) {
                        weakest = p;
                    }
                }
                if (peaks[weakest].value >= delta[cur]) {
                    continue;
                }
                peaks[weakest].index = cur;
                peaks[weakest].value = delta[cur];
                ++replaced[weakest];
                found = weakest;
            } else {
                replaced[npeaks] = 0;
                peaks[npeaks].index = cur;
                peaks[npeaks].value = delta[cur];
                found = npeaks++;
            }
        }
        label[i] = found | (replaced[found] << 8);
    }
    if (overflow) {
        ++core->peak_overflows;
    }
    if ((unsigned long)npeaks > core->peaks_max) {
        core->peaks_max = (unsigned long)npeaks;
    }
    // A label names its peak and the peak's generation: nodes that flowed to a dropped maximum belong to nothing.
    for (int i = 0; i < NVT_NODES; ++i) {
        if (label[i] >= 0) {
            label[i] = (label[i] >> 8) == replaced[label[i] & 0xff] ? (label[i] & 0xff) : -1;
        }
    }
    // One finger can show two maxima a node or two apart (a ridge across it). Left as two blobs, the
    // finger's centroid jumps by half a node whenever the ridge moves; fold into a stronger peak within span.
    int into[MAX_PEAKS];
    for (int p = 0; p < npeaks; ++p) {
        into[p] = p;
        int pr = peaks[p].index / NVT_COLUMNS;
        int pc = peaks[p].index % NVT_COLUMNS;
        for (int q = 0; q < npeaks; ++q) {
            if (q == p) {
                continue;
            }
            int dr = peaks[q].index / NVT_COLUMNS - pr;
            int dc = peaks[q].index % NVT_COLUMNS - pc;
            if (dr < -NVT_MERGE_SPAN || dr > NVT_MERGE_SPAN || dc < -NVT_MERGE_SPAN || dc > NVT_MERGE_SPAN) {
                continue;
            }
            int stronger = peaks[q].value > peaks[p].value || (peaks[q].value == peaks[p].value && q < p);
            if (stronger && (into[p] == p || peaks[q].value > peaks[into[p]].value)) {
                into[p] = q;
            }
        }
    }
    for (int p = 0; p < npeaks; ++p) {
        int r = p;
        while (into[r] != r) {
            r = into[r];   // values rise strictly along the chain, so it ends
        }
        if (r != p) {
            ++core->merges;
        }
        into[p] = r;
    }
    for (int i = 0; i < NVT_NODES; ++i) {
        if (label[i] >= 0) {
            label[i] = into[label[i]];
        }
    }
    *out_npeaks = npeaks;
}

static __attribute__((noinline)) void extract_contacts(const struct nvt_touch_core *core, const struct peak *peaks, int npeaks,
                             struct nvt_contact *found, int *out_nfound, struct palm_blob *palms, int *out_npalms)
{
    const int *delta = core->delta;
    const int *label = core->label;
    struct blob blobs[MAX_PEAKS];
    for (int p = 0; p < npeaks; ++p) {
        memset(&blobs[p], 0, sizeof(blobs[p]));
        blobs[p].peak = peaks[p].value;
        blobs[p].label = p;
    }
    for (int i = 0; i < NVT_NODES; ++i) {
        if (label[i] < 0) {
            continue;
        }
        struct blob *b = &blobs[label[i]];
        int floor = peaks[label[i]].value * NVT_CENTROID_FLOOR / 100;
        if (floor < NVT_COORDINATE_REDUCE) {
            floor = NVT_COORDINATE_REDUCE;
        }
        int w = delta[i] - floor;
        if (w < 0) {
            w = 0;
        }
        b->sum_w += w;
        b->sum_row += (long)w * kRowMap[i / NVT_COLUMNS] * NVT_SUPER_RESOLUTION;
        b->sum_col += (long)w * kColumnMap[i % NVT_COLUMNS] * NVT_SUPER_RESOLUTION;
        ++b->area;
    }
    int nfound = 0;
    int npalms = 0;
    for (int p = 0; p < npeaks; ++p) {
        struct blob *b = &blobs[p];
        if (!b->sum_w) {
            continue;
        }
        // Starting a contact needs the down threshold, keeping one only the up threshold.
        int x = (int)((b->sum_col + b->sum_w / 2) / b->sum_w);
        int y = (int)((b->sum_row + b->sum_w / 2) / b->sum_w);
        if (x < 0) {
            x = 0;
        }
        if (x > NVT_LONG_AXIS_MAX - 1) {
            x = NVT_LONG_AXIS_MAX - 1;
        }
        if (y < 0) {
            y = 0;
        }
        if (y > NVT_SHORT_AXIS_MAX - 1) {
            y = NVT_SHORT_AXIS_MAX - 1;
        }
        x = nvt_touch_map_edge_axis(x, NVT_LONG_AXIS_MAX, 0);
        y = nvt_touch_map_edge_axis(y, NVT_SHORT_AXIS_MAX, 1);
        if (b->area >= NVT_PALM_MIN_NODES) {
            palms[npalms].x = x;
            palms[npalms].y = y;
            palms[npalms].area = b->area;
            ++npalms;
            continue;
        }
        found[nfound].slot = -1;
        found[nfound].tracking_id = 0;
        found[nfound].x = x;
        found[nfound].y = y;
        found[nfound].peak = b->peak;
        found[nfound].area = b->area;
        found[nfound].weight = (int)b->sum_w;
        ++nfound;
    }
    *out_nfound = nfound;
    *out_npalms = npalms;
}

// Track: assign blobs (above the up threshold, within TRACK_RADIUS of predicted position) to fingers
// with least total squared distance; a finger may also take no blob, at the cost of the radius.
static __attribute__((noinline)) void update_slots(struct nvt_touch_core *core, struct nvt_contact *found, int nfound,
                         const struct palm_blob *palms, int npalms, unsigned dt_us,
                         struct nvt_contact *palm_events, int *out_palm_events)
{
    int used_contact[MAX_PEAKS] = {0};
    int match[NVT_SLOTS];
    int npalm_events = 0;
    int frame_new_downs = 0;
    int frame_moving_slots = 0;
    tick_palm_guards(core);
    for (int p = 0; p < npalms; ++p) {
        record_palm_guard(core, palms[p].x, palms[p].y);
    }
    assign_tracks(core, found, nfound, match);
    for (int s = 0; s < NVT_SLOTS; ++s) {
        if (match[s] >= 0) {
            used_contact[match[s]] = 1;
        }
    }
    for (int s = 0; s < NVT_SLOTS; ++s) {
        struct nvt_slot *slot = &core->slots[s];
        if (!slot->active) {
            continue;
        }
        const int best = match[s];
        if (best < 0) {
            int palm_area = 0;
            const int reason = miss_reason(slot, found, used_contact, nfound, palms, npalms, &palm_area);
            if (reason == NVT_MISS_PALM) {
                ++core->ends[NVT_MISS_PALM];
                record_palm_guard(core, slot->rx, slot->ry);
                if (slot->age >= 2 && npalm_events < NVT_SLOTS) {
                    palm_events[npalm_events].slot = s;
                    palm_events[npalm_events].tracking_id = slot->tracking_id;
                    palm_events[npalm_events].x = slot->rx;
                    palm_events[npalm_events].y = slot->ry;
                    palm_events[npalm_events].peak = 0;
                    palm_events[npalm_events].area = palm_area >= NVT_PALM_MIN_NODES ? palm_area : NVT_PALM_MIN_NODES;
                    palm_events[npalm_events].weight = 0;
                    ++npalm_events;
                }
                slot->active = 0;
                continue;
            }
            // A finger is not lifted by one frame without it (int-269: every stroke ended after 60..130 ms,
            // so a swipe never paused and the app switcher never opened); hold it for up to NVT_HOLD_FRAMES.
            if (!slot->missed) {
                slot->miss_reason = reason;
            }
            if (++slot->missed <= NVT_HOLD_FRAMES) {
                continue;
            }
            ++core->ends[slot->miss_reason];
            slot->active = 0;
            continue;
        }
        const int dx = found[best].x - slot->x;
        const int dy = found[best].y - slot->y;
        const int ax = dx < 0 ? -dx : dx;
        const int ay = dy < 0 ? -dy : dy;
        slot->dx = dx / (slot->missed + 1);
        slot->dy = dy / (slot->missed + 1);
        if (slot->missed) {
            ++core->holds_bridged;
            slot->missed = 0;
        }
        found[best].slot = s;
        found[best].tracking_id = slot->tracking_id;
        const int px = slot->rx;
        const int py = slot->ry;
        slot->x = found[best].x;
        slot->y = found[best].y;
        slot->peak = found[best].peak;
        ++slot->age;
        follow(slot, found[best].x, found[best].y, found[best].peak < NVT_DOWN_THRESHOLD, dt_us);
        found[best].x = slot->rx;
        found[best].y = slot->ry;
        if (ax < 4 * NVT_FUZZ && ay < 4 * NVT_FUZZ) {
            const int ox = slot->rx > px ? slot->rx - px : px - slot->rx;
            const int oy = slot->ry > py ? slot->ry - py : py - slot->ry;
            ++core->jitter_frames;
            core->jitter_sum += (unsigned long)(ax + ay);
            core->smoothed_sum += (unsigned long)(ox + oy);
            if (ax > core->jitter_max) {
                core->jitter_max = ax;
            }
            if (ay > core->jitter_max) {
                core->jitter_max = ay;
            }
            if (ox > core->smoothed_max) {
                core->smoothed_max = ox;
            }
            if (oy > core->smoothed_max) {
                core->smoothed_max = oy;
            }
        } else {
            ++frame_moving_slots;
        }
    }
    const int fast_peak = effective_fast_peak(core);
    for (int c = 0; c < nfound; ++c) {
        if (used_contact[c] || found[c].peak < NVT_DOWN_THRESHOLD) {
            continue;
        }
        if (near_palm_guard(core, found[c].x, found[c].y)) {
            ++core->palm_suppressed;
            continue;
        }
        for (int s = 0; s < NVT_SLOTS; ++s) {
            struct nvt_slot *slot = &core->slots[s];
            if (slot->active) {
                continue;
            }
            const int fast = (fast_peak > 0 && found[c].peak >= fast_peak &&
                              found[c].area >= NVT_FAST_PEAK_MIN_AREA);
            slot->active = 1;
            slot->tracking_id = free_tracking_id(core);
            slot->age = fast ? 2 : 1;
            slot->missed = 0;
            slot->x = found[c].x;
            slot->y = found[c].y;
            slot->rx = found[c].x;
            slot->ry = found[c].y;
            slot->fx = (int64_t)found[c].x * NVT_FP_SCALE;
            slot->fy = (int64_t)found[c].y * NVT_FP_SCALE;
            slot->vx = 0;
            slot->vy = 0;
            slot->dx = 0;
            slot->dy = 0;
            slot->peak = found[c].peak;
            found[c].slot = s;
            found[c].tracking_id = slot->tracking_id;
            used_contact[c] = 1;
            if (fast) {
                ++core->fast_downs;
            }
            ++frame_new_downs;
            break;
        }
    }
    if (++core->storm_window_frames > NVT_STORM_WINDOW_FRAMES) {
        core->storm_window_frames = 1u;
        core->storm_downs = 0u;
        core->storm_palms = 0u;
        core->storm_overflow_frames = 0u;
    }
    core->storm_downs += (unsigned)frame_new_downs;
    // Count palm-cancel transitions (finger->palm rejections), NOT steady resting bezel-palm frames,
    // so resting a palm on the bezel while typing never triggers false re-baselines.
    if (npalm_events > 0) {
        core->storm_palms += (unsigned)npalm_events;
    }
    unsigned total_active = 0u;
    unsigned solid_active = 0u;
    for (int s = 0; s < NVT_SLOTS; ++s) {
        if (core->slots[s].active) {
            ++total_active;
            if (core->slots[s].peak >= NVT_FAST_PEAK_THRESHOLD) {
                ++solid_active;
            }
        }
    }
    // Never treat solid high-SNR stationary holds (peak >= NVT_FAST_PEAK_THRESHOLD) as static_storm;
    // gate static-jitter re-baseline strictly to marginal low-SNR motionless noise with no solid contact.
    if (frame_moving_slots > 0 || total_active == 0u || solid_active > 0u) {
        core->storm_multi_jitter_frames = 0u;
        core->storm_single_jitter_frames = 0u;
    } else {
        ++core->storm_single_jitter_frames;
        if (total_active >= NVT_STORM_STATIC_SLOTS) {
            ++core->storm_multi_jitter_frames;
        } else {
            core->storm_multi_jitter_frames = 0u;
        }
    }
    *out_palm_events = npalm_events;
}

static int is_supported_frame_type(unsigned frame_type)
{
    return frame_type == NVT_FRAME_TYPE_BASELINE ||
           frame_type == NVT_FRAME_TYPE_DIFF_ALT ||
           frame_type == NVT_FRAME_TYPE_DIFF;
}

static int collect_output(const struct nvt_touch_core *core, const struct nvt_contact *found, int nfound,
                          const struct nvt_contact *palm_events, int npalm_events,
                          struct nvt_contact *out, int max)
{
    int count = 0;
    for (int p = 0; p < npalm_events && count < max; ++p) {
        out[count++] = palm_events[p];
    }
    for (int c = 0; c < nfound && count < max; ++c) {
        if (found[c].slot < 0 || core->slots[found[c].slot].age < 2) {
            continue;   // report from the second frame on
        }
        out[count++] = found[c];
    }
    for (int s = 0; s < NVT_SLOTS && count < max; ++s) {   // held fingers, where they were last reported
        const struct nvt_slot *slot = &core->slots[s];
        if (!slot->active || !slot->missed || slot->age < 2) {
            continue;
        }
        out[count].slot = s;
        out[count].tracking_id = slot->tracking_id;
        out[count].x = slot->rx;
        out[count].y = slot->ry;
        out[count].peak = 0;
        out[count].area = 0;
        out[count].weight = 0;
        ++count;
    }
    return count;
}

int nvt_touch_process_dt(struct nvt_touch_core *core, const int16_t *matrix, unsigned frame_type,
                         unsigned dt_us, struct nvt_contact *out, int max)
{
    if (!is_supported_frame_type(frame_type)) {
        return 0;
    }
    if (frame_type == NVT_FRAME_TYPE_BASELINE && !core->have_reference && core->rebaselines == 0u) {
        memcpy(core->reference, matrix, sizeof(core->reference));
        core->have_reference = 1;
        core->startup_count = 0;
        return -1;
    }
    if (!core->have_reference) {
        memcpy(core->startup[core->startup_count++], matrix, sizeof(core->reference));
        if (core->startup_count < NVT_STARTUP_FRAMES) {
            return -1;
        }
        form_reference(core);
        return -1;
    }
    ++core->frames_by_type[frame_type != NVT_FRAME_TYPE_BASELINE];
    int active_nodes = 0;
    int neg_active_nodes = 0;
    int max_delta = 0;
    for (int i = 0; i < NVT_NODES; ++i) {
        const int d = delta_at(matrix, core->reference, i);
        core->delta[i] = d;
        if (d >= NVT_NOISE_THRESHOLD) {
            ++active_nodes;
        } else if (d <= -NVT_NOISE_THRESHOLD) {
            ++neg_active_nodes;
        }
        if (d > max_delta) {
            max_delta = d;
        }
    }
    core->last_max_delta = max_delta;
    if (active_nodes >= NVT_MAX_ACTIVE_NODES || neg_active_nodes >= NVT_MAX_ACTIVE_NODES) {
        ++core->noise_frames;
        if (++core->noise_spike_frames >= NVT_REBASELINE_FRAMES) {
            trigger_rebaseline(core, 0);
            return -1;
        }
        int any_slot = 0;
        for (int s = 0; s < NVT_SLOTS; ++s) {
            if (core->slots[s].active) {
                any_slot = 1;
                break;
            }
        }
        if (!any_slot) {
            return 0;
        }
        struct nvt_contact palm_events[NVT_SLOTS];
        int npalm_events = 0;
        update_slots(core, NULL, 0, NULL, 0, clamp_dt_us(dt_us), palm_events, &npalm_events);
        return collect_output(core, NULL, 0, palm_events, npalm_events, out, max);
    }
    core->noise_spike_frames = 0;
    update_reference_drift(core);
    if (!active_nodes) {
        int any_slot = 0;
        for (int s = 0; s < NVT_SLOTS; ++s) {
            if (core->slots[s].active) {
                any_slot = 1;
                break;
            }
        }
        if (!any_slot) {
            if (++core->storm_window_frames > NVT_STORM_WINDOW_FRAMES) {
                core->storm_window_frames = 1u;
                core->storm_downs = 0u;
                core->storm_palms = 0u;
                core->storm_overflow_frames = 0u;
            }
            core->storm_multi_jitter_frames = 0u;
            core->storm_single_jitter_frames = 0u;
            tick_palm_guards(core);
            return 0;
        }
        struct nvt_contact palm_events[NVT_SLOTS];
        int npalm_events = 0;
        update_slots(core, NULL, 0, NULL, 0, clamp_dt_us(dt_us), palm_events, &npalm_events);
        return collect_output(core, NULL, 0, palm_events, npalm_events, out, max);
    }
    const unsigned long prev_overflows = core->peak_overflows;
    struct peak peaks[MAX_PEAKS];
    int npeaks = 0;
    find_and_merge_peaks(core, peaks, &npeaks);
    struct nvt_contact found[MAX_PEAKS];
    struct palm_blob palms[MAX_PEAKS];
    int nfound = 0;
    int npalms = 0;
    extract_contacts(core, peaks, npeaks, found, &nfound, palms, &npalms);
    struct nvt_contact palm_events[NVT_SLOTS];
    int npalm_events = 0;
    update_slots(core, found, nfound, palms, npalms, clamp_dt_us(dt_us), palm_events, &npalm_events);
    if (core->peak_overflows != prev_overflows) {
        ++core->storm_overflow_frames;
    }
    const int burst_storm =
        (core->storm_downs >= NVT_STORM_MAX_DOWNS) ||
        (core->storm_downs >= NVT_STORM_COMBO_DOWNS && core->storm_palms >= NVT_STORM_COMBO_PALMS) ||
        (core->storm_overflow_frames >= NVT_STORM_MAX_OVERFLOWS);
    const int static_storm =
        (core->storm_multi_jitter_frames >= NVT_STORM_MULTI_JITTER_FRAMES) ||
        (core->storm_single_jitter_frames >= NVT_STORM_SINGLE_JITTER_FRAMES);
    if (burst_storm || static_storm) {
        trigger_rebaseline(core, 1);
        return -1;
    }
    return collect_output(core, found, nfound, palm_events, npalm_events, out, max);
}

int nvt_touch_process(struct nvt_touch_core *core, const int16_t *matrix, unsigned frame_type,
                      struct nvt_contact *out, int max)
{
    return nvt_touch_process_dt(core, matrix, frame_type, 0u, out, max);
}
