// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C11 offline analyzer for GPU and display FrameTrace rings (muyu dual-ring + 3fe39c5 compatible).
#ifndef ERHAI_FRAME_TRACE_ANALYZE_H
#define ERHAI_FRAME_TRACE_ANALYZE_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../drivers/soc/frametrace/FrameTrace.h"

typedef struct ErhaiDist {
    size_t n;
    double min_v, p50, p95, p99, max_v, mean;
} ErhaiDist;

typedef struct ErhaiTraceSummary {
    uint64_t gpu_events;
    uint64_t display_events;
    int gpu_wrapped;
    int display_wrapped;
    double duration_s;
    double avg_fps;
    uint64_t shown_frames;
    uint64_t flipped_frames;
    uint64_t copied_frames;
    uint64_t long_frames;
    double long_frame_pct;
    double long_frame_threshold_ms;
    uint64_t gpu_retire_irq;
    uint64_t gpu_retire_polled;
    uint64_t gpu_retire_ring0;
    uint64_t gpu_retire_ring1;
    uint64_t gpu_hw_span_events;
    uint64_t copy_wake_events;
    uint64_t compose_events;
    uint64_t compose_aborted;
    uint64_t flip_work_events;
    uint64_t swap_wait_events;
    uint64_t unfinished_events;
    uint64_t vsync_events;
    uint64_t gpu_cap_samples;
    uint64_t gpu_cap_tcap_nonzero;
    uint64_t gpu_cap_pcap_nonzero;
    uint64_t gpu_cap_ecap_nonzero;
    uint32_t gpu_cap_max_tcap;
    uint32_t gpu_cap_max_pcap;
    uint32_t gpu_cap_max_ecap;
    ErhaiDist frame_ms;
    ErhaiDist submit_to_program_ms;
    ErhaiDist gpu_render_ms;
    ErhaiDist gpu_prior_overlap_ms;
    ErhaiDist gpu_final_tail_ms;
    ErhaiDist gpu_hw_exec_ms;
    ErhaiDist gpu_hw_exec_ring0_ms;
    ErhaiDist gpu_hw_exec_ring1_ms;
    ErhaiDist fence_wait_ms;
    ErhaiDist fence_to_flip_ms;
    ErhaiDist copy_wake_ms;
    ErhaiDist compose_ms;
    ErhaiDist flip_latch_ms;
    ErhaiDist dpu_latch_us;
    ErhaiDist dpu_work_us;
    ErhaiDist swap_wait_ms;
    ErhaiDist program_to_shown_ms;
    ErhaiDist submit_to_shown_ms;
    ErhaiDist gpu_freq_mhz;
    double gpu_avg_busy_permille;
    uint64_t gpu_freq_samples;
} ErhaiTraceSummary;

static inline int erhaiCmpDouble(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

static inline void erhaiComputeDist(double *vals, size_t n, ErhaiDist *out) {
    memset(out, 0, sizeof(*out));
    out->n = n;
    if (!n) return;
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) sum += vals[i];
    qsort(vals, n, sizeof(double), erhaiCmpDouble);
    out->min_v = vals[0];
    out->max_v = vals[n - 1];
    out->mean = sum / (double)n;
    out->p50 = vals[(size_t)((double)(n - 1) * 0.50)];
    out->p95 = vals[(size_t)((double)(n - 1) * 0.95)];
    out->p99 = vals[(size_t)((double)(n - 1) * 0.99)];
}

static inline double erhaiTicksToMs(uint64_t dt, uint32_t numer, uint32_t denom) {
    if (!denom) return 0.0;
    return ((double)dt * (double)numer) / ((double)denom * 1e6);
}

static inline int erhaiCmpEntryTime(const void *a, const void *b) {
    uint64_t ta = ((const ErhaiTraceEntry *)a)->t;
    uint64_t tb = ((const ErhaiTraceEntry *)b)->t;
    return (ta > tb) - (ta < tb);
}

static inline uint32_t erhaiNextFence(uint32_t f) {
    return f == UINT32_MAX ? 1u : f + 1u;
}

// Extract valid entries in chronological order from a raw sysctl/file buffer (ErhaiTraceHeader + slots).
// Returns 0 on success (caller frees *out_entries), non-zero on invalid header or allocation failure.
static inline int erhaiTraceDecode(const uint8_t *buf, size_t len, ErhaiTraceHeader *hdr_out,
                                   ErhaiTraceEntry **out_entries, size_t *out_count, int *out_wrapped) {
    *out_entries = NULL;
    *out_count = 0;
    if (out_wrapped) *out_wrapped = 0;
    if (!buf || len < sizeof(ErhaiTraceHeader)) return -1;
    ErhaiTraceHeader h;
    memcpy(&h, buf, sizeof(h));
    if (h.magic != ERHAI_TRACE_MAGIC || h.version != ERHAI_TRACE_VERSION ||
        h.entryBytes != sizeof(ErhaiTraceEntry)) {
        return -2;
    }
    if (hdr_out) *hdr_out = h;
    if ((size_t)h.capacity > (len - sizeof(h)) / sizeof(ErhaiTraceEntry)) return -3;
    if (h.capacity == 0 || h.next == 0) return 0;
    const ErhaiTraceEntry *slots = (const ErhaiTraceEntry *)(buf + sizeof(ErhaiTraceHeader));
    size_t count = h.next < (uint64_t)h.capacity ? (size_t)h.next : (size_t)h.capacity;
    int wrapped = h.next > (uint64_t)h.capacity;
    if (out_wrapped) *out_wrapped = wrapped;
    ErhaiTraceEntry *arr = (ErhaiTraceEntry *)malloc(count * sizeof(ErhaiTraceEntry));
    if (!arr) return -4;
    size_t k = 0;
    if (!wrapped) {
        for (size_t i = 0; i < count; ++i) {
            if (slots[i].kind != 0) arr[k++] = slots[i];
        }
    } else {
        size_t start = (size_t)(h.next % (uint64_t)h.capacity);
        for (size_t i = 0; i < count; ++i) {
            ErhaiTraceEntry e = slots[(start + i) % (size_t)h.capacity];
            if (e.kind != 0) arr[k++] = e;
        }
    }
    if (k > 1) qsort(arr, k, sizeof(ErhaiTraceEntry), erhaiCmpEntryTime);
    *out_entries = arr;
    *out_count = k;
    return 0;
}

// Find the first kErhaiTraceShown (and optionally first kErhaiTraceSwapSubmit) strictly after start_abs.
// Returns 1 if a shown event was found, 0 otherwise.
static inline int erhaiTraceFindFirstShown(const ErhaiTraceEntry *disp, size_t n_disp, uint64_t start_abs,
                                           uint64_t *shown_abs, uint64_t *submit_abs) {
    if (shown_abs) *shown_abs = 0;
    if (submit_abs) *submit_abs = 0;
    int got_submit = 0;
    for (size_t i = 0; i < n_disp; ++i) {
        if (disp[i].t <= start_abs) continue;
        if (!got_submit && disp[i].kind == kErhaiTraceSwapSubmit) {
            if (submit_abs) *submit_abs = disp[i].t;
            got_submit = 1;
        }
        if (disp[i].kind == kErhaiTraceShown) {
            if (shown_abs) *shown_abs = disp[i].t;
            return 1;
        }
    }
    return 0;
}

typedef struct ErhaiVec {
    double *data;
    size_t len, cap;
} ErhaiVec;

static inline int erhaiVecPush(ErhaiVec *v, double x) {
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 256;
        double *nd = (double *)realloc(v->data, ncap * sizeof(double));
        if (!nd) return -1;
        v->data = nd;
        v->cap = ncap;
    }
    v->data[v->len++] = x;
    return 0;
}

static inline void erhaiVecFree(ErhaiVec *v) {
    free(v->data);
    v->data = NULL;
    v->len = v->cap = 0;
}

typedef struct ErhaiSwapRec {
    uint32_t swap_id;
    uint64_t submit_t;
    uint64_t start_t;
    int has_submit;
    int has_start;
} ErhaiSwapRec;

typedef struct ErhaiContentRec {
    uint32_t content;
    uint32_t fence;
    uint64_t submit_t;
    uint64_t program_t;
    uint64_t fence_done_t;
    uint64_t flip_req_t;
    uint64_t flip_done_t;
    uint32_t latch_us;
    uint32_t dpu_work_us;
    int has_submit, has_program, has_fence_done, has_flip_req, has_flip_done, has_latch_us, has_dpu_work_us;
} ErhaiContentRec;

typedef struct ErhaiGpuSub {
    uint32_t fence;
    uint64_t t;
} ErhaiGpuSub;

typedef struct ErhaiGpuRet {
    uint32_t done;
    uint32_t prev;
    uint32_t ring;
    uint64_t t;
} ErhaiGpuRet;

// Check whether every fence strictly in (prev, done) (skipping 0 on uint32 wrap) has an explicit retire record
// on another ring (!= ring). Bounded to 16 steps so a true multi-fence recovery skip fails fast.
static inline int erhaiOtherRingCoversGap(const ErhaiGpuRet *rets, size_t n_ret,
                                          uint32_t prev, uint32_t done, uint32_t ring) {
    uint32_t next = erhaiNextFence(prev);
    if (done == next) return 1;
    uint32_t cur = next;
    for (unsigned step = 0; step < 16u; ++step) {
        if (cur == done) return 1;
        int found_other = 0;
        for (size_t k = 0; k < n_ret; ++k) {
            if (rets[k].done == cur && rets[k].ring != ring) {
                found_other = 1;
                break;
            }
        }
        if (!found_other) return 0;
        cur = erhaiNextFence(cur);
    }
    return 0;
}

// Analyze decoded GPU and display trace entries into a per-frame latency summary.
// refresh_hz defaults to 120.0 if <= 0; long frames are intervals strictly > 2 refresh periods.
static inline int erhaiTraceAnalyzeEntries(const ErhaiTraceEntry *gpu, size_t n_gpu, int gpu_wrapped,
                                           const ErhaiTraceEntry *disp, size_t n_disp, int disp_wrapped,
                                           uint32_t numer, uint32_t denom, double refresh_hz,
                                           ErhaiTraceSummary *out) {
    memset(out, 0, sizeof(*out));
    out->gpu_events = n_gpu;
    out->display_events = n_disp;
    out->gpu_wrapped = gpu_wrapped;
    out->display_wrapped = disp_wrapped;
    if (refresh_hz <= 0.0) refresh_hz = 120.0;
    out->long_frame_threshold_ms = (2000.0 / refresh_hz);

    ErhaiVec v_prior = {0}, v_tail = {0};
    ErhaiVec v_frame = {0}, v_s2p = {0}, v_gpu = {0}, v_fwait = {0};
    ErhaiVec v_f2f = {0}, v_flip = {0}, v_latch_us = {0}, v_p2s = {0}, v_s2s = {0}, v_gfreq = {0};
    ErhaiVec v_hw = {0}, v_hw0 = {0}, v_hw1 = {0};
    ErhaiVec v_cwake = {0}, v_comp = {0}, v_dwork = {0}, v_swait = {0};

    size_t n_sub = 0, n_ret = 0;
    for (size_t i = 0; i < n_gpu; ++i) {
        const ErhaiTraceEntry *e = &gpu[i];
        if (e->kind == kErhaiTraceGpuSubmit) {
            ++n_sub;
        } else if (e->kind == kErhaiTraceGpuRetire) {
            ++n_ret;
            if (e->c & 1u) ++out->gpu_retire_polled; else ++out->gpu_retire_irq;
            uint32_t rg = (e->c >> 8) & 0xffu;
            if (rg == 0u) ++out->gpu_retire_ring0;
            else if (rg == 1u) ++out->gpu_retire_ring1;
        } else if (e->kind == kErhaiTraceGpuFreq) {
            erhaiVecPush(&v_gfreq, (double)e->a);
            if ((e->c & (1u << 16)) == 0) {
                out->gpu_avg_busy_permille += (double)e->b;
                ++out->gpu_freq_samples;
            }
        } else if (e->kind == kErhaiTraceGpuHwSpan) {
            ++out->gpu_hw_span_events;
            double ms = (double)e->b / 1000.0;
            erhaiVecPush(&v_hw, ms);
            uint32_t rg = e->c & 0xffu;
            if (rg == 0u) erhaiVecPush(&v_hw0, ms);
            else if (rg == 1u) erhaiVecPush(&v_hw1, ms);
        } else if (e->kind == kErhaiTraceGpuCap) {
            uint32_t tcap = e->a & 0xffu;
            uint32_t pcap = (e->a >> 8) & 0xffu;
            uint32_t ecap = (e->a >> 16) & 0xffu;
            ++out->gpu_cap_samples;
            if (tcap) ++out->gpu_cap_tcap_nonzero;
            if (pcap) ++out->gpu_cap_pcap_nonzero;
            if (ecap) ++out->gpu_cap_ecap_nonzero;
            if (tcap > out->gpu_cap_max_tcap) out->gpu_cap_max_tcap = tcap;
            if (pcap > out->gpu_cap_max_pcap) out->gpu_cap_max_pcap = pcap;
            if (ecap > out->gpu_cap_max_ecap) out->gpu_cap_max_ecap = ecap;
        }
    }
    if (out->gpu_freq_samples) out->gpu_avg_busy_permille /= (double)out->gpu_freq_samples;

    ErhaiGpuSub *subs = n_sub ? (ErhaiGpuSub *)malloc(n_sub * sizeof(ErhaiGpuSub)) : NULL;
    ErhaiGpuRet *rets = n_ret ? (ErhaiGpuRet *)malloc(n_ret * sizeof(ErhaiGpuRet)) : NULL;
    if ((n_sub && !subs) || (n_ret && !rets)) {
        free(subs);
        free(rets);
        erhaiVecFree(&v_gfreq);
        erhaiVecFree(&v_hw);
        erhaiVecFree(&v_hw0);
        erhaiVecFree(&v_hw1);
        return -1;
    }
    size_t si = 0, ri = 0;
    for (size_t i = 0; i < n_gpu; ++i) {
        if (gpu[i].kind == kErhaiTraceGpuSubmit) {
            subs[si].fence = gpu[i].a;
            subs[si].t = gpu[i].t;
            ++si;
        } else if (gpu[i].kind == kErhaiTraceGpuRetire) {
            rets[ri].done = gpu[i].a;
            rets[ri].prev = gpu[i].b;
            rets[ri].ring = (gpu[i].c >> 8) & 0xffu;
            rets[ri].t = gpu[i].t;
            ++ri;
        }
    }

    enum { kSwapSlots = 64, kContentSlots = 64 };
    ErhaiSwapRec swaps[kSwapSlots];
    ErhaiContentRec contents[kContentSlots];
    memset(swaps, 0, sizeof(swaps));
    memset(contents, 0, sizeof(contents));
    size_t swap_cursor = 0, content_cursor = 0;

    uint64_t first_shown_t = 0, last_shown_t = 0;
    for (size_t i = 0; i < n_disp; ++i) {
        const ErhaiTraceEntry *e = &disp[i];
        if (e->kind == kErhaiTraceSwapStart) {
            ErhaiSwapRec *sw = NULL;
            for (size_t j = 0; j < kSwapSlots; ++j) {
                size_t idx = (swap_cursor + kSwapSlots - 1 - j) % kSwapSlots;
                if ((swaps[idx].has_submit || swaps[idx].has_start) && swaps[idx].swap_id == e->a) {
                    sw = &swaps[idx];
                    break;
                }
            }
            if (!sw) {
                sw = &swaps[swap_cursor];
                memset(sw, 0, sizeof(*sw));
                sw->swap_id = e->a;
                swap_cursor = (swap_cursor + 1) % kSwapSlots;
            }
            sw->start_t = e->t;
            sw->has_start = 1;
        } else if (e->kind == kErhaiTraceSwapSubmit) {
            ErhaiSwapRec *sw = &swaps[swap_cursor];
            memset(sw, 0, sizeof(*sw));
            sw->swap_id = e->a;
            sw->submit_t = e->t;
            sw->has_submit = 1;
            swap_cursor = (swap_cursor + 1) % kSwapSlots;
        } else if (e->kind == kErhaiTraceSwapWait) {
            ++out->swap_wait_events;
            for (size_t j = 0; j < kSwapSlots; ++j) {
                size_t idx = (swap_cursor + kSwapSlots - 1 - j) % kSwapSlots;
                if (swaps[idx].swap_id != e->a) continue;
                uint64_t ref_t = 0;
                if (swaps[idx].has_submit && swaps[idx].submit_t <= e->t) ref_t = swaps[idx].submit_t;
                else if (swaps[idx].has_start && swaps[idx].start_t <= e->t) ref_t = swaps[idx].start_t;
                else continue;
                erhaiVecPush(&v_swait, erhaiTicksToMs(e->t - ref_t, numer, denom));
                break;
            }
        } else if (e->kind == kErhaiTraceVsync) {
            ++out->vsync_events;
        } else if (e->kind == kErhaiTraceUnfinished) {
            ++out->unfinished_events;
        } else if (e->kind == kErhaiTraceCopyWake) {
            ++out->copy_wake_events;
            erhaiVecPush(&v_cwake, (double)e->b / 1000.0);
        } else if (e->kind == kErhaiTraceComposeDone) {
            ++out->compose_events;
            if (e->c & 8u) ++out->compose_aborted;
            erhaiVecPush(&v_comp, (double)e->b / 1000.0);
        } else if (e->kind == kErhaiTraceFlipWork) {
            ++out->flip_work_events;
            erhaiVecPush(&v_dwork, (double)e->b);
        } else if (e->kind == kErhaiTraceSwapProgram) {
            uint64_t sub_t = 0;
            int has_sub = 0;
            for (size_t j = 0; j < kSwapSlots; ++j) {
                size_t idx = (swap_cursor + kSwapSlots - 1 - j) % kSwapSlots;
                if (swaps[idx].has_submit && swaps[idx].swap_id == e->a && swaps[idx].submit_t <= e->t) {
                    sub_t = swaps[idx].submit_t;
                    has_sub = 1;
                    break;
                }
            }
            ErhaiContentRec *c = &contents[content_cursor];
            memset(c, 0, sizeof(*c));
            c->content = e->c;
            c->fence = e->b;
            c->program_t = e->t;
            c->has_program = 1;
            if (has_sub) { c->submit_t = sub_t; c->has_submit = 1; }
            content_cursor = (content_cursor + 1) % kContentSlots;
        } else if (e->kind == kErhaiTraceFenceDone || e->kind == kErhaiTraceFlipRequest ||
                   e->kind == kErhaiTraceFlipDone || e->kind == kErhaiTraceShown) {
            ErhaiContentRec *c = NULL;
            for (size_t j = 0; j < kContentSlots; ++j) {
                size_t idx = (content_cursor + kContentSlots - 1 - j) % kContentSlots;
                if (contents[idx].has_program && contents[idx].content == e->a) {
                    c = &contents[idx];
                    break;
                }
            }
            if (e->kind == kErhaiTraceFenceDone && c && !c->has_fence_done && e->t >= c->program_t) {
                c->fence_done_t = e->t;
                c->has_fence_done = 1;
                // A merged DisplayHold can cover the programmed fence with a later one (HoldFenceCover).
                if (e->b != 0 && (e->c & 5u) == 5u) c->fence = e->b;
            } else if (e->kind == kErhaiTraceFlipRequest && c) {
                c->flip_req_t = e->t;
                c->has_flip_req = 1;
            } else if (e->kind == kErhaiTraceFlipDone && c) {
                c->flip_done_t = e->t;
                c->has_flip_done = 1;
                if (e->b & (1u << 16)) {
                    c->latch_us = e->c;
                    c->has_latch_us = 1;
                }
            } else if (e->kind == kErhaiTraceShown) {
                ++out->shown_frames;
                if (e->b) ++out->flipped_frames; else ++out->copied_frames;
                if (last_shown_t && e->t >= last_shown_t) {
                    double dt_ms = erhaiTicksToMs(e->t - last_shown_t, numer, denom);
                    erhaiVecPush(&v_frame, dt_ms);
                    if (dt_ms > out->long_frame_threshold_ms) ++out->long_frames;
                }
                if (!first_shown_t) first_shown_t = e->t;
                last_shown_t = e->t;
                if (c) {
                    if (c->has_submit && c->program_t >= c->submit_t)
                        erhaiVecPush(&v_s2p, erhaiTicksToMs(c->program_t - c->submit_t, numer, denom));
                    if (c->has_fence_done && c->fence_done_t >= c->program_t)
                        erhaiVecPush(&v_fwait, erhaiTicksToMs(c->fence_done_t - c->program_t, numer, denom));
                    if (c->has_fence_done && c->has_flip_req && c->flip_req_t >= c->fence_done_t)
                        erhaiVecPush(&v_f2f, erhaiTicksToMs(c->flip_req_t - c->fence_done_t, numer, denom));
                    if (c->has_flip_req && c->has_flip_done && c->flip_done_t >= c->flip_req_t)
                        erhaiVecPush(&v_flip, erhaiTicksToMs(c->flip_done_t - c->flip_req_t, numer, denom));
                    if (c->has_latch_us)
                        erhaiVecPush(&v_latch_us, (double)c->latch_us);
                    if (e->t >= c->program_t)
                        erhaiVecPush(&v_p2s, erhaiTicksToMs(e->t - c->program_t, numer, denom));
                    if (c->has_submit && e->t >= c->submit_t)
                        erhaiVecPush(&v_s2s, erhaiTicksToMs(e->t - c->submit_t, numer, denom));
                    if (c->fence != 0 && n_sub && n_ret) {
                        uint64_t gsub_t = 0;
                        int found_sub = 0;
                        for (size_t s = n_sub; s > 0; --s) {
                            if (subs[s - 1].fence == c->fence && subs[s - 1].t <= e->t) {
                                gsub_t = subs[s - 1].t;
                                found_sub = 1;
                                break;
                            }
                        }
                        if (found_sub) {
                            // Prefer exact retire match (done == c->fence) when dual rings overlap numeric ranges;
                            // otherwise fall back to earliest covering range (prev, done] (3fe39c5 semantics).
                            size_t match_idx = n_ret;
                            for (size_t r = 0; r < n_ret; ++r) {
                                const ErhaiGpuRet *ret = &rets[r];
                                if (ret->t < gsub_t) continue;
                                if (ret->done == c->fence) {
                                    match_idx = r;
                                    break;
                                }
                                if (match_idx == n_ret &&
                                    (int32_t)(c->fence - ret->prev) > 0 &&
                                    (int32_t)(ret->done - c->fence) >= 0) {
                                    match_idx = r;
                                }
                            }
                            if (match_idx < n_ret) {
                                const ErhaiGpuRet *ret = &rets[match_idx];
                                erhaiVecPush(&v_gpu, erhaiTicksToMs(ret->t - gsub_t, numer, denom));
                                // Find immediately preceding retire on the same ring.
                                int has_prev = 0;
                                size_t prev_idx = 0;
                                for (size_t p = match_idx; p > 0; --p) {
                                    if (rets[p - 1].ring == ret->ring) {
                                        prev_idx = p - 1;
                                        has_prev = 1;
                                        break;
                                    }
                                }
                                if (has_prev && rets[prev_idx].done == ret->prev &&
                                    erhaiOtherRingCoversGap(rets, n_ret, ret->prev, ret->done, ret->ring)) {
                                    uint64_t prior = rets[prev_idx].t;
                                    uint64_t split = prior > gsub_t ? prior : gsub_t;
                                    erhaiVecPush(&v_prior, erhaiTicksToMs(split - gsub_t, numer, denom));
                                    erhaiVecPush(&v_tail, erhaiTicksToMs(ret->t - split, numer, denom));
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    if (out->shown_frames >= 2 && last_shown_t > first_shown_t) {
        out->duration_s = erhaiTicksToMs(last_shown_t - first_shown_t, numer, denom) / 1000.0;
        if (out->duration_s > 0.0) out->avg_fps = (double)(out->shown_frames - 1) / out->duration_s;
    }
    if (v_frame.len > 0) out->long_frame_pct = 100.0 * (double)out->long_frames / (double)v_frame.len;

    erhaiComputeDist(v_frame.data, v_frame.len, &out->frame_ms);
    erhaiComputeDist(v_s2p.data, v_s2p.len, &out->submit_to_program_ms);
    erhaiComputeDist(v_gpu.data, v_gpu.len, &out->gpu_render_ms);
    erhaiComputeDist(v_prior.data, v_prior.len, &out->gpu_prior_overlap_ms);
    erhaiComputeDist(v_tail.data, v_tail.len, &out->gpu_final_tail_ms);
    erhaiComputeDist(v_hw.data, v_hw.len, &out->gpu_hw_exec_ms);
    erhaiComputeDist(v_hw0.data, v_hw0.len, &out->gpu_hw_exec_ring0_ms);
    erhaiComputeDist(v_hw1.data, v_hw1.len, &out->gpu_hw_exec_ring1_ms);
    erhaiComputeDist(v_fwait.data, v_fwait.len, &out->fence_wait_ms);
    erhaiComputeDist(v_f2f.data, v_f2f.len, &out->fence_to_flip_ms);
    erhaiComputeDist(v_cwake.data, v_cwake.len, &out->copy_wake_ms);
    erhaiComputeDist(v_comp.data, v_comp.len, &out->compose_ms);
    erhaiComputeDist(v_flip.data, v_flip.len, &out->flip_latch_ms);
    erhaiComputeDist(v_latch_us.data, v_latch_us.len, &out->dpu_latch_us);
    erhaiComputeDist(v_dwork.data, v_dwork.len, &out->dpu_work_us);
    erhaiComputeDist(v_swait.data, v_swait.len, &out->swap_wait_ms);
    erhaiComputeDist(v_p2s.data, v_p2s.len, &out->program_to_shown_ms);
    erhaiComputeDist(v_s2s.data, v_s2s.len, &out->submit_to_shown_ms);
    erhaiComputeDist(v_gfreq.data, v_gfreq.len, &out->gpu_freq_mhz);

    free(subs);
    free(rets);
    erhaiVecFree(&v_prior); erhaiVecFree(&v_tail);
    erhaiVecFree(&v_frame); erhaiVecFree(&v_s2p); erhaiVecFree(&v_gpu); erhaiVecFree(&v_fwait);
    erhaiVecFree(&v_hw); erhaiVecFree(&v_hw0); erhaiVecFree(&v_hw1);
    erhaiVecFree(&v_f2f); erhaiVecFree(&v_cwake); erhaiVecFree(&v_comp);
    erhaiVecFree(&v_flip); erhaiVecFree(&v_latch_us); erhaiVecFree(&v_dwork); erhaiVecFree(&v_swait);
    erhaiVecFree(&v_p2s); erhaiVecFree(&v_s2s); erhaiVecFree(&v_gfreq);
    return 0;
}

static inline void erhaiPrintDistJson(FILE *fp, const char *name, const ErhaiDist *d, int comma) {
    fprintf(fp, "  \"%s\": {\"n\": %zu, \"min\": %.3f, \"p50\": %.3f, \"p95\": %.3f, \"p99\": %.3f, \"max\": %.3f, \"mean\": %.3f}%s\n",
            name, d->n, d->min_v, d->p50, d->p95, d->p99, d->max_v, d->mean, comma ? "," : "");
}

static inline void erhaiPrintTraceSummaryJson(FILE *fp, const ErhaiTraceSummary *s) {
    fprintf(fp, "{\n");
    fprintf(fp, "  \"gpu_events\": %llu, \"gpu_wrapped\": %d,\n",
            (unsigned long long)s->gpu_events, s->gpu_wrapped);
    fprintf(fp, "  \"display_events\": %llu, \"display_wrapped\": %d,\n",
            (unsigned long long)s->display_events, s->display_wrapped);
    fprintf(fp, "  \"duration_s\": %.6f, \"avg_fps\": %.3f,\n", s->duration_s, s->avg_fps);
    fprintf(fp, "  \"shown_frames\": %llu, \"flipped_frames\": %llu, \"copied_frames\": %llu,\n",
            (unsigned long long)s->shown_frames, (unsigned long long)s->flipped_frames, (unsigned long long)s->copied_frames);
    fprintf(fp, "  \"long_frames\": %llu, \"long_frame_pct\": %.3f, \"long_frame_threshold_ms\": %.3f,\n",
            (unsigned long long)s->long_frames, s->long_frame_pct, s->long_frame_threshold_ms);
    fprintf(fp, "  \"gpu_retire_irq\": %llu, \"gpu_retire_polled\": %llu, \"gpu_retire_ring0\": %llu, \"gpu_retire_ring1\": %llu,\n",
            (unsigned long long)s->gpu_retire_irq, (unsigned long long)s->gpu_retire_polled,
            (unsigned long long)s->gpu_retire_ring0, (unsigned long long)s->gpu_retire_ring1);
    fprintf(fp, "  \"gpu_hw_span_events\": %llu, \"copy_wake_events\": %llu, \"compose_events\": %llu, \"compose_aborted\": %llu,\n",
            (unsigned long long)s->gpu_hw_span_events, (unsigned long long)s->copy_wake_events,
            (unsigned long long)s->compose_events, (unsigned long long)s->compose_aborted);
    fprintf(fp, "  \"flip_work_events\": %llu, \"swap_wait_events\": %llu, \"unfinished_events\": %llu, \"vsync_events\": %llu,\n",
            (unsigned long long)s->flip_work_events, (unsigned long long)s->swap_wait_events,
            (unsigned long long)s->unfinished_events, (unsigned long long)s->vsync_events);
    fprintf(fp, "  \"gpu_avg_busy_permille\": %.1f, \"gpu_freq_samples\": %llu,\n",
            s->gpu_avg_busy_permille, (unsigned long long)s->gpu_freq_samples);
    fprintf(fp, "  \"gpu_cap_samples\": %llu, \"gpu_cap_tcap_nonzero\": %llu, \"gpu_cap_pcap_nonzero\": %llu, \"gpu_cap_ecap_nonzero\": %llu, "
                "\"gpu_cap_max_tcap\": %u, \"gpu_cap_max_pcap\": %u, \"gpu_cap_max_ecap\": %u,\n",
            (unsigned long long)s->gpu_cap_samples,
            (unsigned long long)s->gpu_cap_tcap_nonzero,
            (unsigned long long)s->gpu_cap_pcap_nonzero,
            (unsigned long long)s->gpu_cap_ecap_nonzero,
            s->gpu_cap_max_tcap, s->gpu_cap_max_pcap, s->gpu_cap_max_ecap);
    erhaiPrintDistJson(fp, "frame_ms", &s->frame_ms, 1);
    erhaiPrintDistJson(fp, "submit_to_program_ms", &s->submit_to_program_ms, 1);
    erhaiPrintDistJson(fp, "gpu_render_ms", &s->gpu_render_ms, 1);
    erhaiPrintDistJson(fp, "gpu_prior_overlap_ms", &s->gpu_prior_overlap_ms, 1);
    erhaiPrintDistJson(fp, "gpu_final_tail_ms", &s->gpu_final_tail_ms, 1);
    erhaiPrintDistJson(fp, "gpu_hw_exec_ms", &s->gpu_hw_exec_ms, 1);
    erhaiPrintDistJson(fp, "gpu_hw_exec_ring0_ms", &s->gpu_hw_exec_ring0_ms, 1);
    erhaiPrintDistJson(fp, "gpu_hw_exec_ring1_ms", &s->gpu_hw_exec_ring1_ms, 1);
    erhaiPrintDistJson(fp, "fence_wait_ms", &s->fence_wait_ms, 1);
    erhaiPrintDistJson(fp, "fence_to_flip_ms", &s->fence_to_flip_ms, 1);
    erhaiPrintDistJson(fp, "copy_wake_ms", &s->copy_wake_ms, 1);
    erhaiPrintDistJson(fp, "compose_ms", &s->compose_ms, 1);
    erhaiPrintDistJson(fp, "flip_latch_ms", &s->flip_latch_ms, 1);
    erhaiPrintDistJson(fp, "dpu_latch_us", &s->dpu_latch_us, 1);
    erhaiPrintDistJson(fp, "dpu_work_us", &s->dpu_work_us, 1);
    erhaiPrintDistJson(fp, "swap_wait_ms", &s->swap_wait_ms, 1);
    erhaiPrintDistJson(fp, "program_to_shown_ms", &s->program_to_shown_ms, 1);
    erhaiPrintDistJson(fp, "submit_to_shown_ms", &s->submit_to_shown_ms, 1);
    erhaiPrintDistJson(fp, "gpu_freq_mhz", &s->gpu_freq_mhz, 0);
    fprintf(fp, "}\n");
}

#endif
