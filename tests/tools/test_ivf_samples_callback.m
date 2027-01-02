// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host only. Feed two software-decoded NV12 loops to the real VT callback.
// No VideoToolbox session, registry query, or decoder hardware is invoked.
#define main unused_video_bench_main
#include "../../tools/lab/bench/video-vt-bench.m"
#undef main
#include <assert.h>

static CeilingCollector *collector(NSData *ref) {
    CeilingCollector *c = [[CeilingCollector alloc] init];
    MuyuOutputSpec expected = {3840,2160,kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange};
    assert(c && muyu_delivery_init(&c->delivery, 240, expected));
    c->ivfReference = ref;
    c->ivfSamples = calloc(240, sizeof(*c->ivfSamples));
    assert(c->ivfSamples);
    c.inflightSem = dispatch_semaphore_create(0);
    return c;
}

static void read_frame(CVPixelBufferRef pb) {
    assert(!CVPixelBufferLockBaseAddress(pb, 0));
    for (size_t plane = 0; plane < 2; ++plane) {
        const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pb, plane);
        uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(pb, plane);
        assert(base && stride >= 3840);
        for (size_t i = 0; i < (plane ? 1080u : 2160u); ++i) {
            assert(fread(base + i*stride, 1, 3840, stdin) == 3840);
        }
    }
    assert(!CVPixelBufferUnlockBaseAddress(pb, 0));
}

static void emit(CeilingCollector *col, CVPixelBufferRef pb, size_t index, size_t pts) {
    muyu_delivery_submit(&col->delivery, index, monotonic_ns()-1);
    ceiling_output_cb((__bridge void *)col, (void *)(uintptr_t)index, noErr, 0,
                      pb, CMTimeMake((int64_t)pts, 30), CMTimeMake(1, 30));
    assert(!dispatch_semaphore_wait(col.inflightSem, DISPATCH_TIME_NOW));
}

static void alter(CVPixelBufferRef pb, size_t i) {
    assert(!CVPixelBufferLockBaseAddress(pb, 0));
    uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    const size_t uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    if (i == 160) {
        for (size_t row = 0; row < 1080; ++row) {
            for (size_t x = 0; x < 3840; x += 2) {
                uint8_t *p = uv + row*uvs + x;
                uint8_t tmp = p[0]; p[0] = p[1]; p[1] = tmp;
            }
        }
    } else if (i == 170) y[90*ys+96] ^= 1;
    else if (i == 180) uv[45*uvs+96] ^= 1;
    else if (i == 185) uv[45*uvs+97] ^= 1;
    assert(!CVPixelBufferUnlockBaseAddress(pb, 0));
}

static void arguments(void) {
    vt_config_t cfg;
    char *good[] = {"bench","--vp9-4k","--vp9-ivf","fixture","--verify-ivf-samples","ref",
                    "--codec-frames","360","--warmup","1"};
    assert(!parse_args(4, good, &cfg) && !cfg.ivf_samples && cfg.codec_frames == 180);
    assert(!parse_args(6, good, &cfg) && cfg.ivf_samples && cfg.json_only && cfg.codec_frames == 240);
    assert(!parse_args(8, good, &cfg) && cfg.codec_frames == 360);
    assert(parse_args(10, good, &cfg) == 2);
    good[7] = "239"; assert(parse_args(8, good, &cfg) == 2);
    good[7] = "241"; assert(parse_args(8, good, &cfg) == 2);
    good[6] = "--av1-4k"; assert(parse_args(7, good, &cfg) == 2);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        assert(argc == 4);
        arguments();
        const BOOL av1 = !strcmp(argv[1],"av1");
        assert(av1 || !strcmp(argv[1],"vp9"));
        CMVideoCodecType codec = av1 ? kCMVideoCodecType_AV1 : kCMVideoCodecType_VP9;
        NSData *ivf = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[2]]];
        NSData *ref = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[3]]];
        assert(ivf_reference_matches(ivf, ref, codec));
        assert(!ivf_reference_matches(ivf, ref, av1 ? kCMVideoCodecType_VP9 : kCMVideoCodecType_AV1));
        assert(!ivf_reference_matches(ivf, [ref subdataWithRange:NSMakeRange(0, ref.length-1)], codec));
        NSMutableData *corrupt = [ref mutableCopy];
        ((uint8_t *)corrupt.mutableBytes)[corrupt.length-1] ^= 1;
        assert(!ivf_reference_matches(ivf, corrupt, codec));
        assert(!ivf_reference_matches([ivf subdataWithRange:NSMakeRange(0, 64)], ref, codec));
        CeilingCollector *good = collector(ref), *bad = collector(ref);
        NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey:@{},
            (id)kCVPixelBufferExtendedPixelsBottomKey:@16, (id)kCVPixelBufferExtendedPixelsRightKey:@32,
            (id)kCVPixelBufferBytesPerRowAlignmentKey:@256, (id)kCVPixelBufferPlaneAlignmentKey:@4096};
        CVPixelBufferRef pb = NULL;
        assert(!CVPixelBufferCreate(kCFAllocatorDefault, 3840, 2160,
                kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, (__bridge CFDictionaryRef)attrs, &pb));
        assert(pb && CVPixelBufferGetBytesPerRowOfPlane(pb, 0) > 3840);
        for (size_t i = 0; i < 240; ++i) {
            read_frame(pb);
            emit(good, pb, i, i);
            if (i == 120) continue;
            if (i == 160 || i == 170 || i == 180 || i == 185) alter(pb, i);
            const size_t index = i == 200 ? 201 : i == 201 ? 200 : i;
            emit(bad, pb, index, index + (i == 150));
            if (i == 119) emit(bad, pb, 120, 120); // old surface at the loop boundary
        }
        assert(fgetc(stdin) == EOF && !ferror(stdin));
        CVPixelBufferRelease(pb);
        MuyuDeliveryStats clean = muyu_delivery_stats(&good->delivery, 0), faulty = muyu_delivery_stats(&bad->delivery, 0);
        assert(clean.complete && faulty.complete);
        NSDictionary *yes = ivf_sample_evidence(good, codec, &clean);
        NSDictionary *no = ivf_sample_evidence(bad, codec, &faulty);
        assert([yes[@"passed"] boolValue] && ![yes[@"full_frame_verified"] boolValue]);
        assert([yes[@"matched_frames"] intValue] == 240 && [yes[@"loop_boundaries_matched"] intValue] == 1);
        assert(![no[@"passed"] boolValue] && [no[@"matched_frames"] intValue] == 232);
        assert(![no[@"loop_boundaries_matched"] intValue] && [no[@"first_bad_index"] intValue] == 120);
        assert([no[@"first_observed_phase"] intValue] == 119 && [no[@"previous_phase_frames"] intValue] == 2);
        assert([no[@"pts_errors"] intValue] == 1 && [no[@"swapped_uv_frames"] intValue] == 1);
        assert([no[@"wrong_phase_frames"] intValue] == 3 && [no[@"matching_luma_frames"] intValue] == 236);
        assert([no[@"matching_cb_frames"] intValue] == 235 && [no[@"matching_cr_frames"] intValue] == 235);
        NSDictionary *diagnostic = ivf_sample_report(@{@"frames_requested":@240, @"steady_fps":@1,
            @"session_invalidate_ms":@1, @"latency_max_ms":@1, @"future_metric":@1}, yes);
        assert(diagnostic.count == 3 && [diagnostic[@"timing_excluded"] boolValue] &&
               [diagnostic[@"frames_requested"] intValue] == 240 && diagnostic[@"sample_verification"] == yes);
        clean.complete = false;
        assert(![ivf_sample_evidence(good, codec, &clean)[@"passed"] boolValue]);
        NSData *report = [NSJSONSerialization dataWithJSONObject:@{@"clean":yes, @"injected":no}
                            options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:nil];
        assert(report && fwrite(report.bytes, 1, report.length, stdout) == report.length);
        putchar('\n');
    }
    return 0;
}
