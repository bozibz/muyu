// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C11 host unit tests for FrameTraceAnalyze.h (compiled with -fsanitize=address,undefined).
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "FrameTraceAnalyze.h"

static int g_fails = 0;

#define CHECK(cond, msg) do {                                                \
    if (!(cond)) {                                                           \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));    \
        ++g_fails;                                                           \
    }                                                                        \
} while (0)

#define CHECK_NEAR(got, want, eps, msg) do {                                 \
    double _g = (got), _w = (want);                                          \
    if (fabs(_g - _w) > (eps)) {                                             \
        fprintf(stderr, "FAIL [%s:%d]: %s (got %.6f want %.6f)\n",           \
                __FILE__, __LINE__, (msg), _g, _w);                          \
        ++g_fails;                                                           \
    }                                                                        \
} while (0)

static ErhaiTraceEntry mk(uint64_t t, uint32_t kind, uint32_t a, uint32_t b, uint32_t c) {
    ErhaiTraceEntry e = {t, kind, a, b, c};
    return e;
}

static uint8_t *pack_ring(uint32_t cap, uint64_t next, uint32_t numer, uint32_t denom,
                          const ErhaiTraceEntry *slots, size_t *out_len) {
    size_t bytes = sizeof(ErhaiTraceHeader) + (size_t)cap * sizeof(ErhaiTraceEntry);
    uint8_t *buf = (uint8_t *)calloc(1, bytes);
    ErhaiTraceHeader h = {
        ERHAI_TRACE_MAGIC, ERHAI_TRACE_VERSION, (uint32_t)sizeof(ErhaiTraceEntry), cap,
        0u, numer, denom, 0u, next, 999999ull
    };
    memcpy(buf, &h, sizeof(h));
    if (cap && slots) memcpy(buf + sizeof(h), slots, (size_t)cap * sizeof(ErhaiTraceEntry));
    *out_len = bytes;
    return buf;
}

// 1. 3fe39c5 boundary cases: isolated retire, prior overlap >/< gsub_t, recovery skip, DisplayHold cover.
static void test_3fe39c5_boundaries(void) {
    // 1 tick = 1 us (numer=1000, denom=1 -> 1 tick = 1000 ns = 0.001 ms).
    const uint32_t numer = 1000u, denom = 1u;
    ErhaiTraceEntry gpu[] = {
        // Fence 10 submitted at 1000, retired at 3000 (prev=9, r=0: unobserved predecessor -> NO split).
        mk(1000, kErhaiTraceGpuSubmit, 10, 100, 0),
        mk(3000, kErhaiTraceGpuRetire, 10, 9, 0),
        // Fence 11 submitted at 2000 (< prior 3000 -> prior_overlap = 1.0 ms, final_tail = 2.0 ms).
        mk(2000, kErhaiTraceGpuSubmit, 11, 100, 0),
        mk(5000, kErhaiTraceGpuRetire, 11, 10, 0),
        // Fence 12 submitted at 6000 (> prior 5000 -> prior_overlap = 0.0 ms, final_tail = 3.0 ms).
        mk(6000, kErhaiTraceGpuSubmit, 12, 100, 0),
        mk(9000, kErhaiTraceGpuRetire, 12, 11, 0),
        // Fence 13 & 14: single-ring batch / recovery skip (prev=12, done=14 -> NO split).
        mk(10000, kErhaiTraceGpuSubmit, 13, 100, 0),
        mk(10500, kErhaiTraceGpuSubmit, 14, 100, 0),
        mk(14000, kErhaiTraceGpuRetire, 14, 12, 0),
        // DisplayHold merged cover: frame 4 programmed with fence 15, covered by fence 16 at FenceDone.
        mk(15000, kErhaiTraceGpuSubmit, 15, 100, 0),
        mk(15500, kErhaiTraceGpuSubmit, 16, 100, 0),
        mk(16000, kErhaiTraceGpuRetire, 15, 14, 0),  // prev=14 matches 14 above -> isolated
        mk(19000, kErhaiTraceGpuRetire, 16, 15, 0),  // prev=15 matches 15 -> isolated (overlap 0.5, tail 3.0)
        // Non-cover FenceDone (c & 5 != 5) keeps programmed fence 17.
        mk(20000, kErhaiTraceGpuSubmit, 17, 100, 0),
        mk(21000, kErhaiTraceGpuSubmit, 18, 100, 0),
        mk(22000, kErhaiTraceGpuRetire, 17, 16, 0),  // overlap 0.0, tail 2.0
        mk(25000, kErhaiTraceGpuRetire, 18, 17, 0),
    };
    ErhaiTraceEntry disp[] = {
        mk(1200, kErhaiTraceSwapSubmit, 1, 0, 0),
        mk(1300, kErhaiTraceSwapProgram, 1, 10, 100),
        mk(3100, kErhaiTraceFenceDone, 100, 10, 5),
        mk(3200, kErhaiTraceShown, 100, 1, 0),

        mk(2200, kErhaiTraceSwapProgram, 2, 11, 101),
        mk(5100, kErhaiTraceFenceDone, 101, 11, 5),
        mk(5200, kErhaiTraceShown, 101, 1, 0),

        mk(6200, kErhaiTraceSwapProgram, 3, 12, 102),
        mk(9100, kErhaiTraceFenceDone, 102, 12, 5),
        mk(9200, kErhaiTraceShown, 102, 1, 0),

        // Batch skip fence 13: total render 4.0 ms, NO split.
        mk(10200, kErhaiTraceSwapProgram, 4, 13, 103),
        mk(14100, kErhaiTraceFenceDone, 103, 13, 5),
        mk(14200, kErhaiTraceShown, 103, 1, 0),

        // Merged DisplayHold cover: programmed with 15, FenceDone carries 16 with c=5 (retired|fenced).
        mk(15200, kErhaiTraceSwapProgram, 5, 15, 104),
        mk(19100, kErhaiTraceFenceDone, 104, 16, 5),
        mk(19200, kErhaiTraceShown, 104, 1, 0),

        // Non-cover FenceDone (c=1: fenced bit missing) must keep fence 17.
        mk(20200, kErhaiTraceSwapProgram, 6, 17, 105),
        mk(22100, kErhaiTraceFenceDone, 105, 18, 1),
        mk(22200, kErhaiTraceShown, 105, 0, 0x80000000u),
    };
    ErhaiTraceSummary s;
    CHECK(erhaiTraceAnalyzeEntries(gpu, sizeof(gpu) / sizeof(gpu[0]), 0,
                                   disp, sizeof(disp) / sizeof(disp[0]), 0,
                                   numer, denom, 120.0, &s) == 0, "analyze 3fe39c5");
    CHECK(s.shown_frames == 6, "shown_frames == 6");
    CHECK(s.flipped_frames == 5 && s.copied_frames == 1, "flipped/copied counts");
    CHECK(s.gpu_render_ms.n == 6, "all 6 frames matched gpu_render_ms");
    // Only frames 101 (1.0/2.0), 102 (0.0/3.0), 104 (0.5/3.0), 105 (0.0/2.0) have isolated splits.
    CHECK(s.gpu_prior_overlap_ms.n == 4, "4 frames with isolated split");
    CHECK(s.gpu_final_tail_ms.n == 4, "4 tail samples");
    CHECK_NEAR(s.gpu_prior_overlap_ms.min_v, 0.0, 1e-6, "prior min 0.0");
    CHECK_NEAR(s.gpu_prior_overlap_ms.max_v, 1.0, 1e-6, "prior max 1.0");
    CHECK_NEAR(s.gpu_prior_overlap_ms.mean, 0.375, 1e-6, "prior mean (1+0+0.5+0)/4");
    CHECK_NEAR(s.gpu_final_tail_ms.mean, 2.5, 1e-6, "tail mean (2+3+3+2)/4");
}

// 2. uint32_t fence rollover skipping 0: UINT32_MAX -> 1 -> 2.
static void test_fence_rollover_skip_zero(void) {
    const uint32_t numer = 1000u, denom = 1u;
    ErhaiTraceEntry gpu[] = {
        mk(1000, kErhaiTraceGpuSubmit, UINT32_MAX, 10, 0),
        mk(2000, kErhaiTraceGpuRetire, UINT32_MAX, UINT32_MAX - 1u, 0),
        mk(1500, kErhaiTraceGpuSubmit, 1u, 10, 0),
        mk(4000, kErhaiTraceGpuRetire, 1u, UINT32_MAX, 0),  // skips 0!
        mk(4500, kErhaiTraceGpuSubmit, 2u, 10, 0),
        mk(6000, kErhaiTraceGpuRetire, 2u, 1u, 0),
    };
    ErhaiTraceEntry disp[] = {
        mk(1600, kErhaiTraceSwapProgram, 1, 1u, 200),
        mk(4100, kErhaiTraceFenceDone, 200, 1u, 5),
        mk(4200, kErhaiTraceShown, 200, 1, 0),
        mk(4600, kErhaiTraceSwapProgram, 2, 2u, 201),
        mk(6100, kErhaiTraceFenceDone, 201, 2u, 5),
        mk(6200, kErhaiTraceShown, 201, 1, 0),
    };
    ErhaiTraceSummary s;
    CHECK(erhaiTraceAnalyzeEntries(gpu, sizeof(gpu) / sizeof(gpu[0]), 0,
                                   disp, sizeof(disp) / sizeof(disp[0]), 0,
                                   numer, denom, 60.0, &s) == 0, "rollover analyze");
    CHECK(s.gpu_prior_overlap_ms.n == 2, "rollover both split");
    CHECK_NEAR(s.gpu_prior_overlap_ms.min_v, 0.0, 1e-6, "rollover fence 2 prior 0.0");
    CHECK_NEAR(s.gpu_prior_overlap_ms.max_v, 0.5, 1e-6, "rollover fence 1 prior 0.5");
    CHECK_NEAR(s.gpu_final_tail_ms.min_v, 1.5, 1e-6, "rollover fence 2 tail 1.5");
    CHECK_NEAR(s.gpu_final_tail_ms.max_v, 2.0, 1e-6, "rollover fence 1 tail 2.0");
}

// 3. Dual-ring interleaved submits/retires, ring-1 IRQ bit check, and true skip rejection.
static void test_dual_ring_interleaved(void) {
    const uint32_t numer = 1000u, denom = 1u;
    ErhaiTraceEntry gpu[] = {
        mk(1000, kErhaiTraceGpuSubmit, 10, 100, 0),
        mk(1100, kErhaiTraceGpuSubmit, 11, 200, 1),
        mk(3000, kErhaiTraceGpuRetire, 10, 0, (0u << 8) | 0u),       // ring 0 IRQ
        mk(3100, kErhaiTraceGpuHwSpan, 10, 1500, (0x1fu << 8) | 0u), // 1.5 ms ring 0
        mk(3500, kErhaiTraceGpuRetire, 11, 0, (1u << 8) | 0u),       // ring 1 IRQ (c=0x100!)
        mk(3600, kErhaiTraceGpuHwSpan, 11, 2200, (0x1fu << 8) | 1u), // 2.2 ms ring 1
        mk(2500, kErhaiTraceGpuSubmit, 12, 100, 0),
        mk(5000, kErhaiTraceGpuRetire, 12, 10, (0u << 8) | 1u),      // ring 0 polled; 11 covered by ring 1!
        mk(5050, kErhaiTraceGpuHwSpan, 12, 1800, (0x1fu << 8) | 0u), // 1.8 ms ring 0
        mk(3200, kErhaiTraceGpuSubmit, 13, 200, 1),
        mk(6000, kErhaiTraceGpuRetire, 13, 11, (1u << 8) | 0u),      // ring 1 IRQ; 12 covered by ring 0!
        mk(6050, kErhaiTraceGpuHwSpan, 13, 2400, (0x1fu << 8) | 1u), // 2.4 ms ring 1
        // True skip on ring 0 (12 -> 15 with 14 never retired on either ring): must NOT split.
        mk(7000, kErhaiTraceGpuSubmit, 15, 100, 0),
        mk(9000, kErhaiTraceGpuRetire, 15, 12, (0u << 8) | 0u),
    };
    ErhaiTraceEntry disp[] = {
        mk(2600, kErhaiTraceSwapProgram, 1, 12, 300),
        mk(5100, kErhaiTraceFenceDone, 300, 12, 5),
        mk(5200, kErhaiTraceShown, 300, 1, 0),
        mk(3300, kErhaiTraceSwapProgram, 2, 13, 301),
        mk(6100, kErhaiTraceFenceDone, 301, 13, 5),
        mk(6200, kErhaiTraceShown, 301, 1, 0),
        mk(7100, kErhaiTraceSwapProgram, 3, 15, 302),
        mk(9100, kErhaiTraceFenceDone, 302, 15, 5),
        mk(9200, kErhaiTraceShown, 302, 1, 0),
    };
    // Sort gpu array chronologically just like erhaiTraceDecode does.
    qsort(gpu, sizeof(gpu) / sizeof(gpu[0]), sizeof(gpu[0]), erhaiCmpEntryTime);

    ErhaiTraceSummary s;
    CHECK(erhaiTraceAnalyzeEntries(gpu, sizeof(gpu) / sizeof(gpu[0]), 0,
                                   disp, sizeof(disp) / sizeof(disp[0]), 0,
                                   numer, denom, 120.0, &s) == 0, "dual ring analyze");
    CHECK(s.gpu_retire_ring0 == 3 && s.gpu_retire_ring1 == 2, "per-ring retire counts");
    CHECK(s.gpu_retire_irq == 4 && s.gpu_retire_polled == 1, "ring-1 c=0x100 counted as IRQ not polled");
    CHECK(s.gpu_hw_exec_ms.n == 4, "4 HwSpan events");
    CHECK(s.gpu_hw_exec_ring0_ms.n == 2 && s.gpu_hw_exec_ring1_ms.n == 2, "per-ring HwSpan counts");
    CHECK_NEAR(s.gpu_hw_exec_ring0_ms.mean, 1.65, 1e-6, "ring0 hw mean");
    CHECK_NEAR(s.gpu_hw_exec_ring1_ms.mean, 2.30, 1e-6, "ring1 hw mean");
    // Frame 300 (fence 12 on ring 0): prior is fence 10 @ 3000, gsub_t 2500 -> overlap 0.5, tail 2.0.
    // Frame 301 (fence 13 on ring 1): prior is fence 11 @ 3500, gsub_t 3200 -> overlap 0.3, tail 2.5.
    // Frame 302 (fence 15 on ring 0): missing fence 14 -> rejected!
    CHECK(s.gpu_prior_overlap_ms.n == 2, "dual-ring interleaved splits == 2, skip rejected");
    CHECK_NEAR(s.gpu_prior_overlap_ms.min_v, 0.3, 1e-6, "ring1 overlap 0.3");
    CHECK_NEAR(s.gpu_prior_overlap_ms.max_v, 0.5, 1e-6, "ring0 overlap 0.5");
    CHECK_NEAR(s.gpu_final_tail_ms.min_v, 2.0, 1e-6, "ring0 tail 2.0");
    CHECK_NEAR(s.gpu_final_tail_ms.max_v, 2.5, 1e-6, "ring1 tail 2.5");
}

// 4. Overflow-free 19.2 MHz XO ticks -> us conversion.
static void test_xo_ticks_conversion(void) {
    CHECK(erhaiXoTicksToUsSat(0ull) == 0u, "0 ticks -> 0 us");
    CHECK(erhaiXoTicksToUsSat(19ull) == 0u, "19 ticks -> floor 0 us");
    CHECK(erhaiXoTicksToUsSat(20ull) == 1u, "20 ticks -> 1 us");
    CHECK(erhaiXoTicksToUsSat(96ull) == 5u, "96 ticks -> 5 us exact");
    CHECK(erhaiXoTicksToUsSat(19200ull) == 1000u, "19200 ticks -> 1000 us");
    CHECK(erhaiXoTicksToUsSat(19200000ull) == 1000000u, "1s -> 1e6 us");
    // Boundary: exact UINT32_MAX * 96 / 5 = 82463372064 (82463372064 / 96 = 858993459 exact -> 4294967295 us).
    uint64_t exact_max = (uint64_t)UINT32_MAX * 96ull / 5ull;
    CHECK(erhaiXoTicksToUsSat(exact_max) == UINT32_MAX, "exact max -> UINT32_MAX");
    CHECK(erhaiXoTicksToUsSat(exact_max - 20ull) < UINT32_MAX, "just below max < UINT32_MAX");
    CHECK(erhaiXoTicksToUsSat(exact_max + 96ull) == UINT32_MAX, "above max saturates");
    CHECK(erhaiXoTicksToUsSat(UINT64_MAX) == UINT32_MAX, "UINT64_MAX saturates without overflow");
}

// 5. New Display/GPU events: copy_wake, compose, compose_aborted, dpu_work_us, swap_wait_ms, gpu_cap_samples.
static void test_new_metrics_and_caps(void) {
    const uint32_t numer = 1000u, denom = 1u;
    ErhaiTraceEntry gpu[] = {
        mk(100, kErhaiTraceGpuFreq, 950, 420, 9),
        mk(200, kErhaiTraceGpuFreq, 1100, 0, 11 | (1u << 16)),
        mk(210, kErhaiTraceGpuCap, 0u | (0u << 8) | (0u << 16) | (1u << 24), 1100, 11 | (11 << 8) | (1 << 16)),
        mk(310, kErhaiTraceGpuCap, 8u | (9u << 8) | (7u << 16) | (3u << 24), 700, 7 | (7 << 8) | (1 << 16)),
    };
    ErhaiTraceEntry disp[] = {
        mk(100, kErhaiTraceSwapStart, 7, 0, 6),
        mk(150, kErhaiTraceSwapSubmit, 7, 0, 0),
        mk(300, kErhaiTraceSwapProgram, 7, 0, 50),
        mk(400, kErhaiTraceCopyWake, 50, 250, 1),
        mk(800, kErhaiTraceFlipRequest, 50, 0, 0),
        mk(1200, kErhaiTraceFlipDone, 50, (1u << 16), 310),
        mk(1210, kErhaiTraceFlipWork, 50, 95, (1u << 16) | (1u << 17)),
        mk(1400, kErhaiTraceComposeDone, 50, 1800, 1u | (1u << 8) | (4u << 16)),
        mk(1500, kErhaiTraceComposeDone, 50, 400, 1u | 8u), // aborted
        mk(1600, kErhaiTraceSwapWait, 7, 0, 7),
        mk(1650, kErhaiTraceShown, 50, 1, (uint32_t)-120),
        mk(1700, kErhaiTraceVsync, 42, 8333, 3),
        mk(1800, kErhaiTraceUnfinished, 50, 0, 1),
    };
    ErhaiTraceSummary s;
    CHECK(erhaiTraceAnalyzeEntries(gpu, sizeof(gpu) / sizeof(gpu[0]), 0,
                                   disp, sizeof(disp) / sizeof(disp[0]), 0,
                                   numer, denom, 120.0, &s) == 0, "new metrics analyze");
    CHECK(s.gpu_cap_samples == 2, "2 cap samples");
    CHECK(s.gpu_cap_tcap_nonzero == 1 && s.gpu_cap_pcap_nonzero == 1 && s.gpu_cap_ecap_nonzero == 1, "nonzero cap counts");
    CHECK(s.gpu_cap_max_tcap == 8 && s.gpu_cap_max_pcap == 9 && s.gpu_cap_max_ecap == 7, "max cap values");
    CHECK(s.gpu_freq_samples == 1, "vote excluded from busy permille sample count");
    CHECK_NEAR(s.gpu_avg_busy_permille, 420.0, 1e-6, "busy permille");
    CHECK(s.copy_wake_events == 1, "copy_wake_events");
    CHECK_NEAR(s.copy_wake_ms.mean, 0.25, 1e-6, "copy_wake_ms");
    CHECK(s.compose_events == 2 && s.compose_aborted == 1, "compose + aborted");
    CHECK_NEAR(s.compose_ms.mean, 1.1, 1e-6, "compose_ms mean");
    CHECK(s.flip_work_events == 1, "flip_work_events");
    CHECK_NEAR(s.dpu_work_us.mean, 95.0, 1e-6, "dpu_work_us");
    CHECK(s.swap_wait_events == 1, "swap_wait_events");
    CHECK_NEAR(s.swap_wait_ms.mean, 1.45, 1e-6, "swap_wait_ms = (1600 - 150) us = 1.45 ms");
    CHECK(s.vsync_events == 1 && s.unfinished_events == 1, "vsync and unfinished counts");
}

// 6. Decoder validation, wraparound ordering, zero-kind skipping, and overflow guard.
static void test_decoder_robustness(void) {
    ErhaiTraceEntry *out = NULL;
    size_t n = 0;
    int wrapped = 0;
    ErhaiTraceHeader hdr;

    CHECK(erhaiTraceDecode(NULL, 0, &hdr, &out, &n, &wrapped) != 0, "NULL rejected");
    uint8_t tiny[4] = {0};
    CHECK(erhaiTraceDecode(tiny, sizeof(tiny), &hdr, &out, &n, &wrapped) != 0, "short rejected");

    // Bad magic / version / entryBytes.
    size_t blen = 0;
    uint8_t *buf = pack_ring(4, 0, 1, 1, NULL, &blen);
    buf[0] ^= 1;
    CHECK(erhaiTraceDecode(buf, blen, &hdr, &out, &n, &wrapped) == -2, "bad magic rejected");
    free(buf);

    // Huge capacity overflow attempt.
    ErhaiTraceHeader bad = {
        ERHAI_TRACE_MAGIC, ERHAI_TRACE_VERSION, (uint32_t)sizeof(ErhaiTraceEntry),
        UINT32_MAX, 0u, 1u, 1u, 0u, 10u, 0u
    };
    CHECK(erhaiTraceDecode((const uint8_t *)&bad, sizeof(bad), &hdr, &out, &n, &wrapped) == -3,
          "huge capacity rejected");

    // Unallocated default-off ring header (capacity=0, next=0).
    buf = pack_ring(0, 0, 125, 3, NULL, &blen);
    CHECK(erhaiTraceDecode(buf, blen, &hdr, &out, &n, &wrapped) == 0 && n == 0 && out == NULL,
          "empty unallocated ring decodes cleanly");
    free(buf);

    // Empty and short buffers rejected.
    uint8_t dummy = 0;
    CHECK(erhaiTraceDecode(NULL, 0, &hdr, &out, &n, &wrapped) == -1, "null empty buffer rejected");
    CHECK(erhaiTraceDecode(&dummy, 0, &hdr, &out, &n, &wrapped) == -1, "zero-length buffer rejected");
    buf = pack_ring(0, 0, 125, 3, NULL, &blen);
    CHECK(erhaiTraceDecode(buf, sizeof(ErhaiTraceHeader) - 1, &hdr, &out, &n, &wrapped) == -1,
          "truncated header rejected");
    free(buf);

    // Unused ring (next=0) with truncated capacity slots rejected; full-size succeeds.
    buf = pack_ring(4, 0, 125, 3, NULL, &blen);
    CHECK(erhaiTraceDecode(buf, sizeof(ErhaiTraceHeader), &hdr, &out, &n, &wrapped) == -3,
          "unused ring header-only truncated rejected");
    CHECK(erhaiTraceDecode(buf, blen - 1, &hdr, &out, &n, &wrapped) == -3,
          "unused ring one-byte-short truncated rejected");
    CHECK(erhaiTraceDecode(buf, blen, &hdr, &out, &n, &wrapped) == 0 && n == 0 && out == NULL,
          "unused full-size ring decodes cleanly");
    free(buf);

    // Wrapped ring with a zero-kind slot (skipped) and chronological ordering.
    ErhaiTraceEntry slots[4] = {
        mk(500, kErhaiTraceGpuSubmit, 5, 0, 0),
        mk(600, 0, 0, 0, 0), // zero kind skipped
        mk(300, kErhaiTraceGpuSubmit, 3, 0, 0),
        mk(400, kErhaiTraceGpuSubmit, 4, 0, 0),
    };
    buf = pack_ring(4, 6, 1, 1, slots, &blen);
    CHECK(erhaiTraceDecode(buf, blen, &hdr, &out, &n, &wrapped) == 0, "wrapped decode ok");
    CHECK(wrapped == 1 && n == 3, "wrapped flag set and zero-kind skipped");
    CHECK(out[0].t == 300 && out[1].t == 400 && out[2].t == 500, "sorted chronologically");
    free(out);
    free(buf);
}

int main(void) {
    test_3fe39c5_boundaries();
    test_fence_rollover_skip_zero();
    test_dual_ring_interleaved();
    test_xo_ticks_conversion();
    test_new_metrics_and_caps();
    test_decoder_robustness();
    if (g_fails) {
        fprintf(stderr, "test_frametrace_host: %d failure(s)\n", g_fails);
        return 1;
    }
    printf("test_frametrace_host: ALL PASSED\n");
    return 0;
}
