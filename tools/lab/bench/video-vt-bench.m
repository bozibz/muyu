// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * video-vt-bench: headless VideoToolbox 4K encode/decode benchmark CLI.
 *
 * Tests:
 *   - VTCompressionSession 4K (3840x2160) H.264 / HEVC encode (verifies large
 *     IDR keyframes complete cleanly, counts drops/errors, reports FPS + bytes).
 *   - VTDecompressionSession round-trip decode from encoded CMSampleBuffers.
 *   - Optional VP9 / AV1 hardware decode capability check (--skip-vp9 to skip).
 *   - Optional 4K120 HEVC steady-state HW decode ceiling mode (--decode-ceiling,
 *     --ceiling-10bit, --ceiling-frames N, --ceiling-warmup W, --ceiling-inflight N).
 *   - Optional 8K30 HEVC 8-bit HW decode bench (--8k-decode, --8k-frames N, --inflight N).
 *   - Optional 4K VP9 / AV1 HW decode bench (--vp9-4k, --av1-4k, --vp9-ivf PATH, --av1-ivf PATH).
 *   - Optional HEVC 10-bit Main10 (x420) HW encode+decode roundtrip (--hevc-10bit-enc).
 *   - Queries AppleVideoToolboxParavirtualizationDriver (and PianoVideo for
 *     completeness) IORegistry telemetry before & after the run.
 *
 * Build on macOS / arm64e target (use --pagesize 16384 for mixed16k):
 *   clang -arch arm64e -fobjc-arc -O2 -Wall -Wextra \
 *     -framework Foundation -framework VideoToolbox -framework CoreVideo \
 *     -framework CoreMedia -framework IOKit -framework IOSurface \
 *     -o tools/bench/out/video-vt-bench tools/bench/video-vt-bench.m
 *   codesign --force --sign - --pagesize 16384 tools/bench/out/video-vt-bench
 */
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <VideoToolbox/VideoToolbox.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "HvccCheck.h"
#include "Main10Samples.h"
#include "DecodeDelivery.h"
#include "IVFSamples.h"

typedef struct {
    int width;
    int height;
    int frames;
    int fps;
    int gop;
    int bitrate_mbps;
    int skip_vp9;
    int no_hw_spec;
    int require_hw;
    int json_only;
    int do_h264;
    int do_hevc;
    int decode_ceiling;
    int ceiling_10bit;
    int ceiling_frames;
    int ceiling_warmup;
    int ceiling_inflight;
    int inflight;
    int decode_8k;
    int frames_8k;
    int vp9_4k;
    int av1_4k;
    int codec_frames;
    int hevc_10bit_enc;
    int hevc_encode_only;
    int verify_x420;
    int async_finish;
    int warmup_override;
    int frames_explicit;
    const char *vp9_ivf;
    const char *av1_ivf;
    const char *ivf_samples;
    const char *encoder_id;
} vt_config_t;

@interface EncodedPacket : NSObject
@property (nonatomic, assign) CMSampleBufferRef sampleBuffer;
@property (nonatomic, assign) size_t byteSize;
@property (nonatomic, assign) BOOL isKeyframe;
@end

@implementation EncodedPacket
- (void)dealloc {
    if (_sampleBuffer) {
        CFRelease(_sampleBuffer);
        _sampleBuffer = NULL;
    }
}
@end

@interface CodecStats : NSObject
@property (nonatomic, copy) NSString *name;
@property (nonatomic, assign) BOOL encodeOK;
@property (nonatomic, assign) BOOL hwEncoderUsed;
@property (nonatomic, assign) BOOL hwEncoderPropOK;
@property (nonatomic, copy) NSString *encoderID;
@property (nonatomic, strong) NSArray<NSDictionary *> *matchedEncoders;
@property (nonatomic, strong) NSDictionary *encoderProps;
@property (nonatomic, assign) OSStatus encodeStatus;
@property (nonatomic, assign) NSInteger encodedFrames;
@property (nonatomic, assign) NSInteger droppedFrames;
@property (nonatomic, assign) NSInteger encodeErrors;
@property (nonatomic, assign) NSInteger keyframeCount;
@property (nonatomic, assign) size_t maxKeyframeBytes;
@property (nonatomic, assign) size_t totalEncodedBytes;
@property (nonatomic, assign) double encodeSeconds;
@property (nonatomic, assign) double encodeFps;
@property (nonatomic, assign) BOOL decodeOK;
@property (nonatomic, assign) BOOL hwDecoderUsed;
@property (nonatomic, assign) BOOL hwDecoderPropOK;
@property (nonatomic, assign) OSStatus decodeStatus;
@property (nonatomic, assign) NSInteger decodedFrames;
@property (nonatomic, assign) NSInteger decodeErrors;
@property (nonatomic, assign) double decodeSeconds;
@property (nonatomic, assign) double decodeFps;
@end

@implementation CodecStats
@end

@interface EncodeCollector : NSObject
@property (nonatomic, strong) NSMutableArray<EncodedPacket *> *packets;
@property (nonatomic, assign) NSInteger droppedFrames;
@property (nonatomic, assign) NSInteger errors;
@property (nonatomic, assign) NSInteger keyframeCount;
@property (nonatomic, assign) size_t maxKeyframeBytes;
@property (nonatomic, assign) size_t totalBytes;
@end

@implementation EncodeCollector
- (instancetype)init {
    self = [super init];
    if (self) {
        _packets = [NSMutableArray array];
    }
    return self;
}
@end

@interface DecodeCollector : NSObject {
@public
    _Atomic NSInteger decodedFrames;
    _Atomic NSInteger errors;
    BOOL checkX420;
    size_t expectedWidth, expectedHeight;
    _Atomic NSInteger x420Frames;
    _Atomic NSInteger fractionalFrames;
    _Atomic NSInteger matchingFrames;
    _Atomic uint64_t sampledLuma, lumaError;
    _Atomic NSInteger matchingChroma, lowCbFrames, lowCrFrames;
    _Atomic uint64_t sampledPairs, cbError, crError;
}
@end

@implementation DecodeCollector
@end

static uint64_t monotonic_ns(void) {
    return (uint64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

// Separate process, no VT or IORegistry calls. Stream to a second machine
// during a short trial so even a partial transition can be examined. A
// sysctl sample is not an atomic snapshot and may skip intermediate stages.
static int watch_lifecycle(void) {
    const uint64_t start = monotonic_ns();
    uint64_t emitted = 0;
    char previous[448] = {0};
    while (monotonic_ns() - start < 20000000000ull) {
        char row[448] = {0};
        size_t bytes = sizeof(row);
        if (sysctlbyname("machdep.piano_video_lifecycle", row, &bytes, NULL, 0) != 0 ||
            bytes < 2 || bytes > sizeof(row) || row[bytes-1] != '\0') {
            fprintf(stderr, "video lifecycle counters unavailable\n");
            return 2;
        }
        const char *state = strchr(row, ' ');
        const char *closed = strstr(row, " dec=");
        const char *begin = strstr(row, " off_start=");
        const char *done = strstr(row, " off=");
        if (!state || !closed || !begin || !done || strncmp(row, "us=", 3)) return 3;
        uint64_t now = strtoull(row + 3, NULL, 10);
        uint64_t dec = strtoull(closed + strlen(" dec="), NULL, 10);
        uint64_t off_start = strtoull(begin + strlen(" off_start="), NULL, 10);
        uint64_t off = strtoull(done + strlen(" off="), NULL, 10);
        if (!now || now < emitted) return 3;
        if (strcmp(previous, state) || now - emitted >= 100000) {
            if (puts(row) == EOF || fflush(stdout)) return 4;
            strlcpy(previous, state, sizeof(previous));
            emitted = now;
        }
        // Do not spin on a CPU. Sample faster only during power transitions
        // and immediately around the original 1.5 s delayed callback.
        bool near_idle = dec > 0 && now >= dec && now - dec >= 1450000 && now - dec < 1600000;
        usleep(near_idle || off_start > off ? 250 : 4000);
    }
    return 0;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  --width W          Frame width (default: 3840)\n"
        "  --height H         Frame height (default: 2160)\n"
        "  --frames N         Frames to encode/decode per codec (default: 30)\n"
        "  --fps F            Nominal frame rate (default: 30)\n"
        "  --gop N            Max keyframe interval in frames (default: 15)\n"
        "  --bitrate-mbps N   Target average bitrate in Mbps (default: 25)\n"
        "  --codec MODE       h264 | hevc | both (default: both)\n"
        "  --no-hw-spec       Do not pass EnableHardwareAcceleratedVideo* specs\n"
        "  --require-hw       Pass RequireHardwareAcceleratedVideoEncoder\n"
        "  --encoder-id ID    Request a specific EncoderID\n"
        "  --skip-vp9         Skip VP9/AV1 decoder capability probe\n"
        "  --decode-ceiling   Run 4K120 HEVC steady-state HW decode ceiling bench\n"
        "  --ceiling-10bit    Use HEVC Main10 (x420) for --decode-ceiling\n"
        "  --ceiling-frames N Total decoded frames in --decode-ceiling (default: 300)\n"
        "  --ceiling-warmup W Warm-up frames discarded in --decode-ceiling (default: 30)\n"
        "  --ceiling-inflight N Max in-flight decode frames in --decode-ceiling (default: 6)\n"
        "  --inflight N       Max in-flight frames for --8k-decode/--vp9-4k/--av1-4k (default: 4)\n"
        "  --warmup W         Warm-up frames for --8k-decode/--vp9-4k/--av1-4k\n"
        "  --8k-decode        Run 7680x4320 HEVC 8-bit @ 30fps HW decode bench\n"
        "  --8k-frames N      Total decoded frames in --8k-decode (default: 90)\n"
        "  --vp9-4k           Run 3840x2160 VP9 (vp09) HW decode bench (embedded 1I+14P GOP)\n"
        "  --av1-4k           Run 3840x2160 AV1 (av01) HW decode bench (embedded 1I+14P GOP)\n"
        "  --vp9-ivf PATH     Optional external VP9 IVF file for --vp9-4k\n"
        "  --av1-ivf PATH     Optional external AV1 IVF file for --av1-4k\n"
        "  --verify-ivf-samples PATH  Compare one motion IVF with its sparse reference (240 frames, JSON, no FPS)\n"
        "  --codec-frames N   Total decoded frames in --vp9-4k/--av1-4k (default: 180)\n"
        "  --hevc-10bit-enc   Run HEVC 10-bit Main10 (x420) HW encode+decode roundtrip\n"
        "  --main10-encode-only   End after hardware encode and hvcC verification\n"
        "  --main10-verify        Require hardware and check decoded x420 luma and chroma\n"
        "  --watch-lifecycle      Standalone 20 s read-only video power/IRQ trace\n"
        "  --main10-async-finish  Verify with the last frame delivered asynchronously\n"
        "  --json             Emit JSON only to stdout\n"
        "  --help, -h         Show this help\n",
        prog);
}

static int parse_int_arg(const char *s, int min_v, int *out) {
    if (!s || !*s) return -1;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end == s || *end != '\0' || v < min_v || v > INT32_MAX) return -1;
    *out = (int)v;
    return 0;
}

static int parse_args(int argc, char **argv, vt_config_t *cfg) {
    cfg->width = 3840;
    cfg->height = 2160;
    cfg->frames = 30;
    cfg->fps = 30;
    cfg->gop = 15;
    cfg->bitrate_mbps = 25;
    cfg->skip_vp9 = 0;
    cfg->no_hw_spec = 0;
    cfg->require_hw = 0;
    cfg->json_only = 0;
    cfg->do_h264 = 1;
    cfg->do_hevc = 1;
    cfg->decode_ceiling = 0;
    cfg->ceiling_10bit = 0;
    cfg->ceiling_frames = 300;
    cfg->ceiling_warmup = 30;
    cfg->ceiling_inflight = 6;
    cfg->inflight = 4;
    cfg->decode_8k = 0;
    cfg->frames_8k = 90;
    cfg->vp9_4k = 0;
    cfg->av1_4k = 0;
    cfg->codec_frames = 180;
    cfg->hevc_10bit_enc = 0;
    cfg->hevc_encode_only = cfg->verify_x420 = cfg->async_finish = 0;
    cfg->warmup_override = -1;
    cfg->frames_explicit = 0;
    cfg->vp9_ivf = NULL;
    cfg->av1_ivf = NULL;
    cfg->ivf_samples = NULL;
    cfg->encoder_id = NULL;
    bool codecFramesExplicit = false;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage(argv[0]);
            return 1;
        } else if (strcmp(arg, "--width") == 0 && i + 1 < argc) {
            if (parse_int_arg(argv[++i], 64, &cfg->width) != 0) return 2;
        } else if (strcmp(arg, "--height") == 0 && i + 1 < argc) {
            if (parse_int_arg(argv[++i], 64, &cfg->height) != 0) return 2;
        } else if (strcmp(arg, "--frames") == 0 && i + 1 < argc) {
            if (parse_int_arg(argv[++i], 1, &cfg->frames) != 0) return 2;
            cfg->frames_explicit = 1;
        } else if (strcmp(arg, "--fps") == 0 && i + 1 < argc) {
            if (parse_int_arg(argv[++i], 1, &cfg->fps) != 0) return 2;
        } else if (strcmp(arg, "--gop") == 0 && i + 1 < argc) {
            if (parse_int_arg(argv[++i], 1, &cfg->gop) != 0) return 2;
        } else if (strcmp(arg, "--bitrate-mbps") == 0 && i + 1 < argc) {
            if (parse_int_arg(argv[++i], 1, &cfg->bitrate_mbps) != 0) return 2;
        } else if (strcmp(arg, "--codec") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "h264") == 0) {
                cfg->do_h264 = 1; cfg->do_hevc = 0;
            } else if (strcmp(m, "hevc") == 0) {
                cfg->do_h264 = 0; cfg->do_hevc = 1;
            } else if (strcmp(m, "both") == 0) {
                cfg->do_h264 = 1; cfg->do_hevc = 1;
            } else {
                fprintf(stderr, "ERROR: invalid --codec '%s' (expected h264|hevc|both)\n", m);
                return 2;
            }
        } else if (strcmp(arg, "--no-hw-spec") == 0) {
            cfg->no_hw_spec = 1;
        } else if (strcmp(arg, "--require-hw") == 0) {
            cfg->require_hw = 1;
        } else if (strcmp(arg, "--encoder-id") == 0 && i + 1 < argc) {
            cfg->encoder_id = argv[++i];
        } else if (strcmp(arg, "--skip-vp9") == 0) {
            cfg->skip_vp9 = 1;
        } else if (strcmp(arg, "--decode-ceiling") == 0) {
            cfg->decode_ceiling = 1;
        } else if (strcmp(arg, "--ceiling-10bit") == 0) {
            cfg->ceiling_10bit = 1;
        } else if (strcmp(arg, "--ceiling-frames") == 0 && i + 1 < argc) {
            if (parse_int_arg(argv[++i], 2, &cfg->ceiling_frames) != 0) return 2;
        } else if (strcmp(arg, "--ceiling-warmup") == 0 && i + 1 < argc) {
            if (parse_int_arg(argv[++i], 0, &cfg->ceiling_warmup) != 0) return 2;
        } else if (strcmp(arg, "--ceiling-inflight") == 0 && i + 1 < argc) {
            if (parse_int_arg(argv[++i], 1, &cfg->ceiling_inflight) != 0) return 2;
            if (cfg->ceiling_inflight > 32) {
                fprintf(stderr, "ERROR: --ceiling-inflight (%d) must be in 1..32\n", cfg->ceiling_inflight);
                return 2;
            }
        } else if (strcmp(arg, "--inflight") == 0 && i + 1 < argc) {
            if (parse_int_arg(argv[++i], 1, &cfg->inflight) != 0) return 2;
            if (cfg->inflight > 32) {
                fprintf(stderr, "ERROR: --inflight (%d) must be in 1..32\n", cfg->inflight);
                return 2;
            }
        } else if (strcmp(arg, "--warmup") == 0 && i + 1 < argc) {
            if (parse_int_arg(argv[++i], 0, &cfg->warmup_override) != 0) return 2;
        } else if (strcmp(arg, "--8k-decode") == 0) {
            cfg->decode_8k = 1;
        } else if (strcmp(arg, "--8k-frames") == 0 && i + 1 < argc) {
            if (parse_int_arg(argv[++i], 2, &cfg->frames_8k) != 0) return 2;
        } else if (strcmp(arg, "--vp9-4k") == 0) {
            cfg->vp9_4k = 1;
        } else if (strcmp(arg, "--av1-4k") == 0) {
            cfg->av1_4k = 1;
        } else if (strcmp(arg, "--vp9-ivf") == 0 && i + 1 < argc) {
            cfg->vp9_ivf = argv[++i];
        } else if (strcmp(arg, "--av1-ivf") == 0 && i + 1 < argc) {
            cfg->av1_ivf = argv[++i];
        } else if (strcmp(arg, "--verify-ivf-samples") == 0 && i + 1 < argc) {
            if (cfg->ivf_samples) return 2;
            cfg->ivf_samples = argv[++i];
        } else if (strcmp(arg, "--codec-frames") == 0 && i + 1 < argc) {
            if (parse_int_arg(argv[++i], 2, &cfg->codec_frames) != 0) return 2;
            codecFramesExplicit = true;
        } else if (strcmp(arg, "--hevc-10bit-enc") == 0) {
            cfg->hevc_10bit_enc = 1;
        } else if (strcmp(arg, "--main10-encode-only") == 0) {
            cfg->hevc_10bit_enc = cfg->hevc_encode_only = cfg->require_hw = 1;
        } else if (strcmp(arg, "--main10-verify") == 0 || strcmp(arg, "--main10-async-finish") == 0) {
            cfg->hevc_10bit_enc = cfg->verify_x420 = cfg->require_hw = 1;
            if (strcmp(arg, "--main10-async-finish") == 0) cfg->async_finish = 1;
        } else if (strcmp(arg, "--json") == 0) {
            cfg->json_only = 1;
        } else {
            fprintf(stderr, "ERROR: unknown or incomplete option: %s\n", arg);
            print_usage(argv[0]);
            return 2;
        }
    }
    if (cfg->ivf_samples) {
        const char *path = cfg->vp9_4k ? cfg->vp9_ivf : cfg->av1_ivf;
        if (!codecFramesExplicit) cfg->codec_frames = 2 * MUYU_IVF_FRAMES;
        if (cfg->vp9_4k + cfg->av1_4k != 1 || !path || !*path || !*cfg->ivf_samples ||
            (cfg->vp9_ivf && cfg->av1_ivf) || cfg->hevc_10bit_enc || cfg->decode_ceiling || cfg->decode_8k ||
            cfg->frames_explicit || cfg->no_hw_spec || cfg->warmup_override > 0 ||
            cfg->codec_frames < 2 * MUYU_IVF_FRAMES || cfg->codec_frames % MUYU_IVF_FRAMES) {
            fprintf(stderr, "Use one external motion IVF, no warm-up and two or more complete 120-frame loops.\n");
            return 2;
        }
        cfg->json_only = 1;
        cfg->warmup_override = 0;
    }
    if ((cfg->hevc_encode_only || cfg->verify_x420) &&
        ((cfg->hevc_encode_only && cfg->verify_x420) || cfg->no_hw_spec || cfg->decode_ceiling ||
         cfg->decode_8k || cfg->vp9_4k || cfg->av1_4k)) {
        fprintf(stderr, "Main10 diagnostics require one hardware workload per run.\n");
        return 2;
    }
    if ((cfg->decode_ceiling && cfg->ceiling_warmup > cfg->ceiling_frames - 2) ||
        ((cfg->vp9_4k || cfg->av1_4k) && cfg->warmup_override > cfg->codec_frames - 2) ||
        (cfg->decode_8k && cfg->warmup_override > cfg->frames_8k - 2)) {
        fprintf(stderr, "ERROR: decode timing requires at least two frames after warm-up\n");
        return 2;
    }
    return 0;
}

static NSDictionary *query_service_props(const char *className, NSArray<NSString *> *keys) {
    NSMutableDictionary *out = [NSMutableDictionary dictionary];
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching(className));
    if (svc != IO_OBJECT_NULL) {
        out[@"service_present"] = @YES;
        CFMutableDictionaryRef props = NULL;
        if (IORegistryEntryCreateCFProperties(svc, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
            NSDictionary *dict = CFBridgingRelease(props);
            for (NSString *k in keys) {
                id v = dict[k];
                if (!v) continue;
                if ([v isKindOfClass:[NSNumber class]] || [v isKindOfClass:[NSString class]]) {
                    out[k] = v;
                } else {
                    out[k] = [v description];
                }
            }
        }
        IOObjectRelease(svc);
    } else {
        out[@"service_present"] = @NO;
    }
    return out;
}

static NSDictionary *query_vtpv_counters(void) {
    NSArray<NSString *> *vtpvKeys = @[
        @"IOUserClientClass",
        @"piano-video-vt-guest-gate",
        @"piano-video-vt-opens",
        @"piano-video-vt-closes",
        @"piano-video-vt-messages",
        @"piano-video-vt-refused",
        @"piano-video-vt-sent",
        @"piano-video-vt-dropped",
        @"piano-video-vt-dec-sessions",
        @"piano-video-vt-enc-sessions",
        @"piano-video-vt-dec-frames-in",
        @"piano-video-vt-dec-frames",
        @"piano-video-vt-enc-frames",
        @"piano-video-vt-vp9-frames",
        @"piano-video-vt-av1-frames",
        @"piano-video-vt-errors",
        @"piano-video-vt-last-error",
        @"piano-video-vt-last-error-stage",
        @"piano-video-vt-quarantine",
        @"piano-video-vt-ready",
        @"piano-video-vt-enc-enabled",
        @"piano-video-vt-vp9-enabled",
        @"piano-video-vt-av1-enabled",
        @"piano-video-vt-hevc10-enabled",
        @"piano-video-vt-direct-mode",
        @"piano-video-vt-irq-active",
        @"piano-video-vt-opp-mhz",
        @"piano-video-vt-zc-hits",
        @"piano-video-vt-zc-misses",
        @"piano-video-vt-avg-ack-us",
        @"piano-video-vt-avg-ack-ms",
        @"piano-video-vt-prefetch-depth"
    ];
    NSMutableDictionary *out = [query_service_props("AppleVideoToolboxParavirtualizationDriver", vtpvKeys) mutableCopy];
    int32_t vtSysctl = 0;
    size_t vtLen = sizeof(vtSysctl);
    if (sysctlbyname("kern.piano_video_vt", &vtSysctl, &vtLen, NULL, 0) == 0 && vtLen == sizeof(vtSysctl)) {
        out[@"kern.piano_video_vt"] = @(vtSysctl);
    }
    return out;
}

static NSDictionary *query_pianovideo_counters(void) {
    NSArray<NSString *> *pvKeys = @[
        @"piano-video",
        @"piano-video-survey",
        @"piano-video-bringup",
        @"piano-video-first-error",
        @"piano-video-decode-count",
        @"piano-video-encode-count"
    ];
    NSMutableDictionary *out = [query_service_props("PianoVideo", pvKeys) mutableCopy];
    const char *sysctl_names[] = {
        "machdep.piano_video_stats",
        "machdep.piano_video_frames",
        NULL
    };
    for (int i = 0; sysctl_names[i]; i++) {
        char buf[256];
        size_t len = sizeof(buf) - 1;
        if (sysctlbyname(sysctl_names[i], buf, &len, NULL, 0) == 0 && len > 0) {
            buf[len] = '\0';
            NSString *k = [NSString stringWithUTF8String:sysctl_names[i]];
            out[k] = [NSString stringWithUTF8String:buf];
        }
    }
    return out;
}

static long long counter_delta(NSDictionary *before, NSDictionary *after, NSString *key) {
    id a = after[key];
    id b = before[key];
    if (![a isKindOfClass:[NSNumber class]] || ![b isKindOfClass:[NSNumber class]]) {
        return 0;
    }
    return [a longLongValue] - [b longLongValue];
}

static NSDictionary *compute_vtpv_delta(NSDictionary *before, NSDictionary *after) {
    return @{
        @"opens_delta": @(counter_delta(before, after, @"piano-video-vt-opens")),
        @"closes_delta": @(counter_delta(before, after, @"piano-video-vt-closes")),
        @"messages_delta": @(counter_delta(before, after, @"piano-video-vt-messages")),
        @"refused_delta": @(counter_delta(before, after, @"piano-video-vt-refused")),
        @"sent_delta": @(counter_delta(before, after, @"piano-video-vt-sent")),
        @"dropped_delta": @(counter_delta(before, after, @"piano-video-vt-dropped")),
        @"dec_sessions_delta": @(counter_delta(before, after, @"piano-video-vt-dec-sessions")),
        @"enc_sessions_delta": @(counter_delta(before, after, @"piano-video-vt-enc-sessions")),
        @"dec_frames_in_delta": @(counter_delta(before, after, @"piano-video-vt-dec-frames-in")),
        @"dec_frames_delta": @(counter_delta(before, after, @"piano-video-vt-dec-frames")),
        @"enc_frames_delta": @(counter_delta(before, after, @"piano-video-vt-enc-frames")),
        @"vp9_frames_delta": @(counter_delta(before, after, @"piano-video-vt-vp9-frames")),
        @"av1_frames_delta": @(counter_delta(before, after, @"piano-video-vt-av1-frames")),
        @"errors_delta": @(counter_delta(before, after, @"piano-video-vt-errors")),
        @"zc_hits_delta": @(counter_delta(before, after, @"piano-video-vt-zc-hits")),
        @"zc_misses_delta": @(counter_delta(before, after, @"piano-video-vt-zc-misses"))
    };
}

static id json_safe_value(id v) {
    if (!v) return nil;
    if ([v isKindOfClass:[NSString class]] || [v isKindOfClass:[NSNumber class]]) {
        return v;
    }
    if ([v isKindOfClass:[NSArray class]]) {
        NSMutableArray *arr = [NSMutableArray array];
        for (id item in (NSArray *)v) {
            id s = json_safe_value(item);
            if (s) [arr addObject:s];
        }
        return arr;
    }
    if ([v isKindOfClass:[NSDictionary class]]) {
        NSMutableDictionary *d = [NSMutableDictionary dictionary];
        [(NSDictionary *)v enumerateKeysAndObjectsUsingBlock:^(id key, id obj, BOOL *stop) {
            (void)stop;
            id s = json_safe_value(obj);
            if (s) d[[key description]] = s;
        }];
        return d;
    }
    return [v description];
}

static NSString *read_session_string_prop(VTSessionRef session, CFStringRef key) {
    if (!session || !key) return nil;
    CFTypeRef val = NULL;
    OSStatus st = VTSessionCopyProperty(session, key, kCFAllocatorDefault, &val);
    if (st != noErr || !val) {
        if (val) CFRelease(val);
        return nil;
    }
    NSString *out = nil;
    if (CFGetTypeID(val) == CFStringGetTypeID()) {
        out = [(__bridge NSString *)val copy];
    } else {
        out = [[(__bridge id)val description] copy];
    }
    CFRelease(val);
    return out;
}

static NSDictionary *copy_encoder_diagnostics(VTSessionRef session) {
    NSMutableDictionary *diag = [NSMutableDictionary dictionary];
    NSArray<NSString *> *keys = @[
        (__bridge NSString *)kVTCompressionPropertyKey_EncoderID,
        (__bridge NSString *)kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
        (__bridge NSString *)kVTCompressionPropertyKey_RealTime,
        (__bridge NSString *)kVTCompressionPropertyKey_AverageBitRate,
        (__bridge NSString *)kVTCompressionPropertyKey_ExpectedFrameRate,
        (__bridge NSString *)kVTCompressionPropertyKey_MaxKeyFrameInterval,
        @"VTRating",
        @"IsHardwareAccelerated",
    ];
    for (NSString *k in keys) {
        CFTypeRef val = NULL;
        OSStatus st = VTSessionCopyProperty(session, (__bridge CFStringRef)k, kCFAllocatorDefault, &val);
        if (st == noErr && val) {
            id safe = json_safe_value(CFBridgingRelease(val));
            if (safe) diag[k] = safe;
        } else if (val) {
            CFRelease(val);
        }
    }
    return diag;
}

static NSArray<NSDictionary *> *list_encoders_for_codec(CMVideoCodecType codec) {
    CFArrayRef rawList = NULL;
    OSStatus st = VTCopyVideoEncoderList(NULL, &rawList);
    if (st != noErr || !rawList) {
        if (rawList) CFRelease(rawList);
        return @[];
    }
    NSArray *list = CFBridgingRelease(rawList);
    NSMutableArray<NSDictionary *> *matched = [NSMutableArray array];
    for (NSDictionary *entry in list) {
        if (![entry isKindOfClass:[NSDictionary class]]) continue;
        NSNumber *ct = entry[(__bridge NSString *)kVTVideoEncoderList_CodecType];
        if (!ct || ct.unsignedIntValue != (unsigned int)codec) continue;
        id safe = json_safe_value(entry);
        if ([safe isKindOfClass:[NSDictionary class]]) {
            [matched addObject:safe];
        }
    }
    return matched;
}

static BOOL read_session_bool_prop(VTSessionRef session, CFStringRef key, BOOL *outOK) {
    if (outOK) *outOK = NO;
    if (!session || !key) return NO;
    CFTypeRef val = NULL;
    OSStatus st = VTSessionCopyProperty(session, key, kCFAllocatorDefault, &val);
    if (st != noErr || !val) {
        if (val) CFRelease(val);
        return NO;
    }
    BOOL result = NO;
    if (CFGetTypeID(val) == CFBooleanGetTypeID()) {
        result = CFBooleanGetValue((CFBooleanRef)val);
        if (outOK) *outOK = YES;
    }
    CFRelease(val);
    return result;
}

static BOOL sample_buffer_is_keyframe(CMSampleBufferRef sb) {
    CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (!atts || CFArrayGetCount(atts) == 0) return YES;
    CFDictionaryRef first = (CFDictionaryRef)CFArrayGetValueAtIndex(atts, 0);
    if (!first) return YES;
    CFBooleanRef notSync = (CFBooleanRef)CFDictionaryGetValue(first, kCMSampleAttachmentKey_NotSync);
    if (!notSync) return YES;
    return !CFBooleanGetValue(notSync);
}

static void encode_output_cb(void *refcon, void *frameRefcon, OSStatus status,
                             VTEncodeInfoFlags infoFlags, CMSampleBufferRef sampleBuffer) {
    (void)frameRefcon;
    EncodeCollector *col = (__bridge EncodeCollector *)refcon;
    @synchronized(col) {
        if (status != noErr) {
            col.errors += 1;
            return;
        }
        if (infoFlags & kVTEncodeInfo_FrameDropped) {
            col.droppedFrames += 1;
        }
        if (!sampleBuffer || !CMSampleBufferDataIsReady(sampleBuffer)) {
            return;
        }
        size_t sz = CMSampleBufferGetTotalSampleSize(sampleBuffer);
        BOOL isKey = sample_buffer_is_keyframe(sampleBuffer);
        CFRetain(sampleBuffer);
        EncodedPacket *pkt = [[EncodedPacket alloc] init];
        pkt.sampleBuffer = sampleBuffer;
        pkt.byteSize = sz;
        pkt.isKeyframe = isKey;
        [col.packets addObject:pkt];
        col.totalBytes += sz;
        if (isKey) {
            col.keyframeCount += 1;
            if (sz > col.maxKeyframeBytes) {
                col.maxKeyframeBytes = sz;
            }
        }
    }
}

// Only the optional synthetic Main10 diagnostic reads pixels. Record counts,
// never surfaces. A 10-bit container alone does not establish low-bit detail.
static BOOL sample_x420(DecodeCollector *col, CVPixelBufferRef pb, uintptr_t ticket) {
    if (!ticket || ticket > INT32_MAX) return NO;
    const uint32_t frame = (uint32_t)(ticket - 1u);
    if (!pb || CVPixelBufferGetPixelFormatType(pb) != kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
        CVPixelBufferGetPlaneCount(pb) != 2 || CVPixelBufferGetWidth(pb) != col->expectedWidth ||
        CVPixelBufferGetHeight(pb) != col->expectedHeight ||
        CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return NO;
    const uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    const BOOL valid = base && col->expectedWidth <= stride / 2 &&
        col->expectedHeight <= CVPixelBufferGetHeightOfPlane(pb, 0);
    const MuyuMain10Samples s = muyu_main10_samples(valid ? base : NULL, col->expectedWidth,
                                                   col->expectedHeight, stride, frame);
    const size_t pairs = col->expectedWidth / 2, rows = col->expectedHeight / 2;
    const BOOL uvValid = pairs <= CVPixelBufferGetWidthOfPlane(pb, 1) &&
                         rows <= CVPixelBufferGetHeightOfPlane(pb, 1);
    const MuyuMain10Chroma uv = muyu_main10_chroma(uvValid ? CVPixelBufferGetBaseAddressOfPlane(pb, 1) : NULL,
                                                   pairs, rows, CVPixelBufferGetBytesPerRowOfPlane(pb, 1), frame);
    if (CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess ||
        !s.count || !uv.cb.count || uv.cb.count != uv.cr.count)
        return NO;
    atomic_fetch_add_explicit(&col->sampledPairs, uv.cb.count, memory_order_relaxed);
    atomic_fetch_add_explicit(&col->cbError, uv.cb.error, memory_order_relaxed);
    atomic_fetch_add_explicit(&col->crError, uv.cr.error, memory_order_relaxed);
    if (uv.cb.low_bits) atomic_fetch_add_explicit(&col->lowCbFrames, 1, memory_order_relaxed);
    if (uv.cr.low_bits) atomic_fetch_add_explicit(&col->lowCrFrames, 1, memory_order_relaxed);
    if (muyu_chroma_in_phase(uv, frame)) atomic_fetch_add_explicit(&col->matchingChroma, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&col->x420Frames, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&col->sampledLuma, s.count, memory_order_relaxed);
    atomic_fetch_add_explicit(&col->lumaError, s.error, memory_order_relaxed);
    if (s.low_bits) atomic_fetch_add_explicit(&col->fractionalFrames, 1, memory_order_relaxed);
    if (muyu_main10_in_phase(s, frame)) atomic_fetch_add_explicit(&col->matchingFrames, 1, memory_order_relaxed);
    return YES;
}

static void decode_output_cb(void *refcon, void *frameRefcon, OSStatus status,
                             VTDecodeInfoFlags infoFlags, CVImageBufferRef imageBuffer,
                             CMTime pts, CMTime duration) {
    (void)pts; (void)duration;
    DecodeCollector *col = (__bridge DecodeCollector *)refcon;
    if (status != noErr || !imageBuffer || (infoFlags & kVTDecodeInfo_FrameDropped) ||
        (col->checkX420 && !sample_x420(col, imageBuffer, (uintptr_t)frameRefcon))) {
        atomic_fetch_add_explicit(&col->errors, 1, memory_order_relaxed);
        return;
    }
    atomic_fetch_add_explicit(&col->decodedFrames, 1, memory_order_relaxed);
}

static void fill_test_pixel_buffer(CVPixelBufferRef pb, int frameIdx) {
    CVPixelBufferLockBaseAddress(pb, 0);
    size_t w = CVPixelBufferGetWidth(pb);
    size_t h = CVPixelBufferGetHeight(pb);
    uint8_t *yBase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    uint8_t *uvBase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    uint8_t phase = (uint8_t)(frameIdx * 11);

    for (size_t y = 0; y < h; y++) {
        uint8_t *row = yBase + y * yStride;
        uint8_t v = (uint8_t)(((y * 2) + phase) & 0xFF);
        /* Deterministic horizontal stripes + moving bar so IDR frames are non-trivial. */
        memset(row, v, w);
        size_t barX = ((size_t)frameIdx * 97U + y) % (w > 64 ? w - 64 : 1);
        size_t barLen = w > 64 ? 64 : w;
        memset(row + barX, (uint8_t)(v ^ 0xA5), barLen);
    }
    size_t uvH = h / 2;
    for (size_t y = 0; y < uvH; y++) {
        uint8_t *row = uvBase + y * uvStride;
        uint8_t uVal = (uint8_t)(64 + ((y + frameIdx * 7) & 0x7F));
        uint8_t vVal = (uint8_t)(192 - ((y + frameIdx * 5) & 0x7F));
        for (size_t x = 0; x + 1 < w; x += 2) {
            row[x] = uVal;
            row[x + 1] = vVal;
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
}

static CodecStats *run_codec_roundtrip(NSString *name, CMVideoCodecType codec, const vt_config_t *cfg) {
    CodecStats *st = [[CodecStats alloc] init];
    st.name = name;

    st.matchedEncoders = list_encoders_for_codec(codec);

    EncodeCollector *encCol = [[EncodeCollector alloc] init];
    VTCompressionSessionRef enc = NULL;
    NSMutableDictionary *encSpec = [NSMutableDictionary dictionary];
    if (!cfg->no_hw_spec) {
        encSpec[(id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder] = @YES;
    }
    if (cfg->require_hw) {
        encSpec[(id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder] = @YES;
    }
    if (cfg->encoder_id && cfg->encoder_id[0] != '\0') {
        encSpec[(id)kVTVideoEncoderSpecification_EncoderID] = [NSString stringWithUTF8String:cfg->encoder_id];
    }
    OSStatus err = VTCompressionSessionCreate(
        kCFAllocatorDefault, cfg->width, cfg->height, codec,
        (__bridge CFDictionaryRef)encSpec, NULL, kCFAllocatorDefault,
        encode_output_cb, (__bridge void *)encCol, &enc);
    st.encodeStatus = err;
    if (err != noErr || !enc) {
        if (enc) CFRelease(enc);
        st.encodeOK = NO;
        return st;
    }

    BOOL encHwPropOK = NO;
    st.hwEncoderUsed = read_session_bool_prop(
        enc, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, &encHwPropOK);
    st.hwEncoderPropOK = encHwPropOK;
    st.encoderID = read_session_string_prop(enc, kVTCompressionPropertyKey_EncoderID);
    st.encoderProps = copy_encoder_diagnostics(enc);

    int64_t bitrateBps = (int64_t)cfg->bitrate_mbps * 1000LL * 1000LL;
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_RealTime, kCFBooleanFalse);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@(cfg->fps));
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)@(cfg->gop));
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@(bitrateBps));
    VTCompressionSessionPrepareToEncodeFrames(enc);

    NSDictionary *pbAttrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id)kCVPixelBufferWidthKey: @(cfg->width),
        (id)kCVPixelBufferHeightKey: @(cfg->height),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{}
    };
    CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(enc);
    uint64_t encT0 = monotonic_ns();

    for (int i = 0; i < cfg->frames; i++) {
        CVPixelBufferRef pb = NULL;
        CVReturn cvr = kCVReturnError;
        if (pool) {
            cvr = CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb);
        }
        if (cvr != kCVReturnSuccess || !pb) {
            cvr = CVPixelBufferCreate(kCFAllocatorDefault, (size_t)cfg->width, (size_t)cfg->height,
                                      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                      (__bridge CFDictionaryRef)pbAttrs, &pb);
        }
        if (cvr != kCVReturnSuccess || !pb) {
            @synchronized(encCol) { encCol.errors += 1; }
            continue;
        }
        fill_test_pixel_buffer(pb, i);
        CMTime pts = CMTimeMake(i, cfg->fps);
        CMTime dur = CMTimeMake(1, cfg->fps);
        NSDictionary *frameProps = (i % cfg->gop == 0)
            ? @{ (id)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES }
            : nil;
        OSStatus er = VTCompressionSessionEncodeFrame(
            enc, pb, pts, dur, (__bridge CFDictionaryRef)frameProps, NULL, NULL);
        CVPixelBufferRelease(pb);
        if (er != noErr) {
            @synchronized(encCol) { encCol.errors += 1; }
            st.encodeStatus = er;
        }
    }
    OSStatus finErr = VTCompressionSessionCompleteFrames(enc, kCMTimeInvalid);
    uint64_t encT1 = monotonic_ns();
    if (finErr != noErr && st.encodeStatus == noErr) {
        st.encodeStatus = finErr;
    }
    BOOL postEncHwPropOK = NO;
    BOOL postEncHwUsed = read_session_bool_prop(
        enc, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, &postEncHwPropOK);
    if (postEncHwPropOK) {
        st.hwEncoderPropOK = YES;
        st.hwEncoderUsed = postEncHwUsed;
    }
    NSString *postEncID = read_session_string_prop(enc, kVTCompressionPropertyKey_EncoderID);
    if (postEncID) st.encoderID = postEncID;
    NSDictionary *postProps = copy_encoder_diagnostics(enc);
    if (postProps.count > 0) st.encoderProps = postProps;
    VTCompressionSessionInvalidate(enc);
    CFRelease(enc);

    st.encodedFrames = (NSInteger)encCol.packets.count;
    st.droppedFrames = encCol.droppedFrames;
    st.encodeErrors = encCol.errors;
    st.keyframeCount = encCol.keyframeCount;
    st.maxKeyframeBytes = encCol.maxKeyframeBytes;
    st.totalEncodedBytes = encCol.totalBytes;
    st.encodeSeconds = (double)(encT1 - encT0) / 1e9;
    st.encodeFps = st.encodeSeconds > 0.0 ? (double)st.encodedFrames / st.encodeSeconds : 0.0;
    st.encodeOK = (st.encodeStatus == noErr && st.encodeErrors == 0 &&
                   st.droppedFrames == 0 && st.encodedFrames > 0);

    if (encCol.packets.count == 0) {
        return st;
    }

    /* Decode round-trip */
    CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(encCol.packets[0].sampleBuffer);
    if (!fmt) {
        st.decodeOK = NO;
        st.decodeStatus = kCMFormatDescriptionError_InvalidParameter;
        return st;
    }

    DecodeCollector *decCol = [[DecodeCollector alloc] init];
    VTDecompressionOutputCallbackRecord decCB = {
        .decompressionOutputCallback = decode_output_cb,
        .decompressionOutputRefCon = (__bridge void *)decCol
    };
    NSDictionary *destAttrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{}
    };
    NSDictionary *decSpec = cfg->no_hw_spec
        ? nil
        : @{ (id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @YES };
    VTDecompressionSessionRef dec = NULL;
    OSStatus derr = VTDecompressionSessionCreate(
        kCFAllocatorDefault, fmt, (__bridge CFDictionaryRef)decSpec, (__bridge CFDictionaryRef)destAttrs, &decCB, &dec);
    st.decodeStatus = derr;
    if (derr != noErr || !dec) {
        if (dec) CFRelease(dec);
        st.decodeOK = NO;
        return st;
    }

    BOOL decHwPropOK = NO;
    st.hwDecoderUsed = read_session_bool_prop(
        dec, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, &decHwPropOK);
    st.hwDecoderPropOK = decHwPropOK;

    uint64_t decT0 = monotonic_ns();
    for (EncodedPacket *pkt in encCol.packets) {
        VTDecodeInfoFlags flagsOut = 0;
        OSStatus dr = VTDecompressionSessionDecodeFrame(dec, pkt.sampleBuffer, 0, NULL, &flagsOut);
        if (dr != noErr) {
            atomic_fetch_add_explicit(&decCol->errors, 1, memory_order_relaxed);
            st.decodeStatus = dr;
        }
    }
    OSStatus werr = VTDecompressionSessionWaitForAsynchronousFrames(dec);
    uint64_t decT1 = monotonic_ns();
    if (werr != noErr && st.decodeStatus == noErr) {
        st.decodeStatus = werr;
    }
    BOOL postDecHwPropOK = NO;
    BOOL postDecHwUsed = read_session_bool_prop(
        dec, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, &postDecHwPropOK);
    if (postDecHwPropOK) {
        st.hwDecoderPropOK = YES;
        st.hwDecoderUsed = postDecHwUsed;
    }
    VTDecompressionSessionInvalidate(dec);
    CFRelease(dec);

    st.decodedFrames = atomic_load_explicit(&decCol->decodedFrames, memory_order_relaxed);
    st.decodeErrors = atomic_load_explicit(&decCol->errors, memory_order_relaxed);
    st.decodeSeconds = (double)(decT1 - decT0) / 1e9;
    st.decodeFps = st.decodeSeconds > 0.0 ? (double)st.decodedFrames / st.decodeSeconds : 0.0;
    st.decodeOK = (st.decodeStatus == noErr && st.decodeErrors == 0 && st.decodedFrames > 0);
    return st;
}

static NSDictionary *probe_hw_decoder(NSString *label, CMVideoCodecType codec, const char *atomKey,
                                      const uint8_t *atomBytes, size_t atomLen, int width, int height,
                                      int noHwSpec) {
    BOOL hwSupported = VTIsHardwareDecodeSupported(codec);
    NSMutableDictionary *info = [@{
        @"codec": label,
        @"hw_decode_supported": @(hwSupported),
        @"session_attempted": @NO,
        @"session_ok": @NO,
        @"session_status": @(0),
        @"hw_decoder_used": @NO,
        @"hw_decoder_prop_ok": @NO
    } mutableCopy];

    NSData *extData = [NSData dataWithBytes:atomBytes length:atomLen];
    NSDictionary *extAtoms = @{ [NSString stringWithUTF8String:atomKey]: extData };
    NSDictionary *exts = @{ (id)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms: extAtoms };
    CMVideoFormatDescriptionRef fmt = NULL;
    OSStatus ferr = CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault, codec, width, height, (__bridge CFDictionaryRef)exts, &fmt);
    info[@"format_desc_status"] = @(ferr);
    if (ferr != noErr || !fmt) {
        return info;
    }

    info[@"session_attempted"] = @YES;
    DecodeCollector *decCol = [[DecodeCollector alloc] init];
    VTDecompressionOutputCallbackRecord decCB = {
        .decompressionOutputCallback = decode_output_cb,
        .decompressionOutputRefCon = (__bridge void *)decCol
    };
    NSDictionary *decSpec = noHwSpec
        ? nil
        : @{ (id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @YES };
    NSDictionary *destAttrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{}
    };
    VTDecompressionSessionRef dec = NULL;
    OSStatus derr = VTDecompressionSessionCreate(
        kCFAllocatorDefault, fmt, (__bridge CFDictionaryRef)decSpec, (__bridge CFDictionaryRef)destAttrs, &decCB, &dec);
    info[@"session_status"] = @(derr);
    if (derr == noErr && dec) {
        info[@"session_ok"] = @YES;
        BOOL propOK = NO;
        BOOL hwUsed = read_session_bool_prop(
            dec, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, &propOK);
        info[@"hw_decoder_used"] = @(hwUsed);
        info[@"hw_decoder_prop_ok"] = @(propOK);
        VTDecompressionSessionInvalidate(dec);
        CFRelease(dec);
    } else if (dec) {
        CFRelease(dec);
    }
    CFRelease(fmt);
    return info;
}

@interface CeilingCollector : NSObject {
@public
    MuyuDelivery delivery;
    MuyuIVFObservation *ivfSamples;
    NSData *ivfReference;
    _Atomic int32_t firstCbError;
    _Atomic uint8_t surfaceInspected;
}
@property (nonatomic, assign) NSInteger warmupFrames;
@property (nonatomic, strong) dispatch_semaphore_t inflightSem;
@property (nonatomic, assign) OSType surfaceFormat;
@property (nonatomic, assign) size_t surfacePlanes;
@property (nonatomic, assign) size_t surfaceP0Stride;
@property (nonatomic, assign) size_t surfaceP0Align;
@property (nonatomic, assign) size_t surfaceUvOffset;
@property (nonatomic, assign) BOOL hasIOSurface;
@end

@implementation CeilingCollector
- (void)dealloc { free(delivery.slots); free(ivfSamples); }
@end

static void ceiling_release_slot(CeilingCollector *col, size_t idx, unsigned flags) {
    if (muyu_delivery_release(&col->delivery.slots[idx], flags)) {
        dispatch_semaphore_signal(col.inflightSem);
    }
}

static NSDictionary *delivery_evidence(const MuyuDeliveryStats *s) {
    return @{
        @"version": @1, @"complete": s->complete ? @YES : @NO,
        @"submitted": @(s->submitted), @"callbacks": @(s->callbacks),
        @"unique_callbacks": @(s->uniqueCallbacks), @"validated_frames": @(s->delivered),
        @"missing_callbacks": @(s->missing), @"duplicate_callbacks": @(s->duplicates),
        @"invalid_indices": @(s->invalidIndices), @"unsubmitted_indices": @(s->notSubmitted),
        @"sync_error_frames": @(s->syncErrors), @"callback_error_frames": @(s->callbackErrors),
        @"null_images": @(s->nullImages), @"missing_iosurfaces": @(s->noSurface),
        @"wrong_formats": @(s->wrongFormat), @"wrong_sizes": @(s->wrongSize),
        @"wrong_planes": @(s->wrongPlanes), @"invalid_timestamps": @(s->badTimestamps),
        @"completion_inversions": @(s->reordered), @"pixel_content_verified": @NO
    };
}

static unsigned ceiling_image_flags(MuyuOutputSpec expected, CVPixelBufferRef pb) {
    if (!pb) return MUYU_NO_IMAGE;
    if (CFGetTypeID(pb) != CVPixelBufferGetTypeID()) return MUYU_BAD_FORMAT;
    unsigned flags = muyu_delivery_shape(expected, (MuyuOutputSpec){
        CVPixelBufferGetWidth(pb), CVPixelBufferGetHeight(pb), CVPixelBufferGetPixelFormatType(pb)});
    IOSurfaceRef surf = CVPixelBufferGetIOSurface(pb);
    if (!surf) return flags | MUYU_NO_SURFACE;
    flags |= muyu_delivery_shape(expected, (MuyuOutputSpec){
        IOSurfaceGetWidth(surf), IOSurfaceGetHeight(surf), IOSurfaceGetPixelFormat(surf)});
    if (CVPixelBufferGetPlaneCount(pb) != 2 || IOSurfaceGetPlaneCount(surf) != 2 ||
        IOSurfaceGetWidthOfPlane(surf, 0) != expected.width ||
        IOSurfaceGetHeightOfPlane(surf, 0) != expected.height ||
        IOSurfaceGetWidthOfPlane(surf, 1) != (expected.width + 1) / 2 ||
        IOSurfaceGetHeightOfPlane(surf, 1) != (expected.height + 1) / 2) {
        flags |= MUYU_BAD_PLANES;
    }
    return flags;
}

static void fill_test_pixel_buffer_x420(CVPixelBufferRef pb, int frameIdx) {
    CVPixelBufferLockBaseAddress(pb, 0);
    size_t w = CVPixelBufferGetWidth(pb);
    size_t h = CVPixelBufferGetHeight(pb);
    uint16_t *yBase = (uint16_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    size_t yStrideBytes = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    uint16_t *uvBase = (uint16_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t uvStrideBytes = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    uint16_t phase = (uint16_t)((frameIdx * 29) & 0x1FF);

    for (size_t y = 0; y < h; y++) {
        uint16_t *row = (uint16_t *)((uint8_t *)yBase + y * yStrideBytes);
        uint16_t y10 = (uint16_t)(64 + ((y * 3 + phase) % 876));
        uint16_t yVal = (uint16_t)(y10 << 6);
        size_t barX = ((size_t)frameIdx * 97U + y) % (w > 64 ? w - 64 : 1);
        size_t barEnd = barX + (w > 64 ? 64 : w);
        for (size_t x = 0; x < w; x++) {
            row[x] = (x >= barX && x < barEnd) ? (uint16_t)((y10 ^ 0x155) << 6) : yVal;
        }
    }
    size_t uvH = h / 2;
    for (size_t y = 0; y < uvH; y++) {
        uint16_t *row = (uint16_t *)((uint8_t *)uvBase + y * uvStrideBytes);
        uint16_t uVal = (uint16_t)((256 + ((y + frameIdx * 13) & 0x1FF)) << 6);
        uint16_t vVal = (uint16_t)((768 - ((y + frameIdx * 11) & 0x1FF)) << 6);
        for (size_t x = 0; x + 1 < w; x += 2) {
            row[x] = uVal;
            row[x + 1] = vVal;
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
}

static MuyuIVFObservation ivf_sample_buffer(NSData *reference, CVPixelBufferRef pb, size_t index, CMTime pts) {
    bool validPTS = CMTIME_IS_NUMERIC(pts) && pts.epoch == 0 &&
                    CMTimeCompare(pts, CMTimeMake((int64_t)index, MUYU_IVF_FPS)) == 0;
    MuyuIVFObservation result = {.seen=true, .ptsOK=validPTS, .phase=-1};
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return result;
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(pb);
    const uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    const uint8_t *chroma = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    const uintptr_t start = (uintptr_t)IOSurfaceGetBaseAddress(surface);
    const size_t size = IOSurfaceGetAllocSize(surface);
    const size_t yOffset = (uintptr_t)luma - start, uvOffset = (uintptr_t)chroma - start;
    if (start && yOffset < uvOffset && uvOffset < size) {
        result = muyu_ivf_compare(reference.bytes, reference.length, index, validPTS,
            luma, CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvOffset - yOffset,
            chroma, CVPixelBufferGetBytesPerRowOfPlane(pb, 1), size - uvOffset);
    }
    if (CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) result.readable = false;
    return result;
}

static void ceiling_output_cb(void *refcon, void *frameRefcon, OSStatus status,
                              VTDecodeInfoFlags infoFlags, CVImageBufferRef imageBuffer,
                              CMTime pts, CMTime duration) {
    (void)duration;
    uint64_t now = monotonic_ns();
    CeilingCollector *col = (__bridge CeilingCollector *)refcon;
    uintptr_t idx = (uintptr_t)frameRefcon;
    MuyuOutputSlot *slot = muyu_delivery_claim(&col->delivery, idx);
    if (!slot) return;
    slot->completeNs = now;
    unsigned flags = (infoFlags & kVTDecodeInfo_FrameDropped) ? MUYU_DROPPED : 0;
    if (status != noErr) {
        int32_t expected = 0;
        atomic_compare_exchange_strong_explicit(&col->firstCbError, &expected, (int32_t)status,
                                                memory_order_relaxed, memory_order_relaxed);
        flags |= MUYU_CB_ERROR;
    }
    if (!flags) flags = ceiling_image_flags(col->delivery.expected, imageBuffer);
    if (!flags && col->ivfSamples) {
        col->ivfSamples[idx] = ivf_sample_buffer(col->ivfReference, imageBuffer, idx, pts);
    }
    // Per-frame validation reads metadata. Preserve the existing one-time
    // layout sample without locking every frame or reading its pixels.
    if (!flags && idx >= (uintptr_t)col.warmupFrames &&
        !atomic_load_explicit(&col->surfaceInspected, memory_order_relaxed) &&
        atomic_exchange_explicit(&col->surfaceInspected, 1, memory_order_acq_rel) == 0) {
        IOSurfaceRef surf = CVPixelBufferGetIOSurface(imageBuffer);
        if (surf) {
            col.hasIOSurface = YES;
            col.surfaceFormat = IOSurfaceGetPixelFormat(surf);
            col.surfacePlanes = IOSurfaceGetPlaneCount(surf);
            if (col.surfacePlanes >= 2) {
                col.surfaceP0Stride = IOSurfaceGetBytesPerRowOfPlane(surf, 0);
                if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
                    uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(surf);
                    uint8_t *p0 = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, 0);
                    uint8_t *p1 = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, 1);
                    if (p0 && base) col.surfaceP0Align = ((size_t)(p0 - base)) & 4095u;
                    if (p0 && p1 && p1 > p0) col.surfaceUvOffset = (size_t)(p1 - p0);
                    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
                }
            }
        }
    }
    ceiling_release_slot(col, idx, flags);
}

static NSString *fourcc_string(OSType fc) {
    char s[5] = {
        (char)((fc >> 24) & 0xFF), (char)((fc >> 16) & 0xFF),
        (char)((fc >> 8) & 0xFF), (char)(fc & 0xFF), '\0'
    };
    return [NSString stringWithUTF8String:s];
}

static MuyuHvcc compressed_hevc_format(CMFormatDescriptionRef fmt) {
    NSDictionary *atoms = fmt ? (__bridge NSDictionary *)CMFormatDescriptionGetExtension(
        fmt, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms) : nil;
    NSData *data = [atoms isKindOfClass:[NSDictionary class]] ? atoms[@"hvcC"] : nil;
    if (![data isKindOfClass:[NSData class]]) return muyu_hvcc_header(NULL, 0);
    return muyu_hvcc_header(data.bytes, data.length);
}

static NSDictionary *run_decode_ceiling_params(const vt_config_t *cfg, int width, int height,
                                               int fps, int total, int warmupReq, int maxInflight,
                                               int tenBit, int gopMax,
                                               NSDictionary *vtpvBefore,
                                               NSDictionary **outMid, BOOL *outOK) {
    const int encFps = 30;
    const int warmup = warmupReq < total ? warmupReq : (total - 1);
    const int measured = total - warmup;
    const int gopLen = total < gopMax ? total : gopMax;
    NSString *modeName = [NSString stringWithFormat:@"%dx%d@%d-hevc-%s",
                          width, height, fps, tenBit ? "10bit" : "8bit"];
    NSString *gopEncoderID = (cfg->encoder_id && cfg->encoder_id[0] != '\0')
        ? [NSString stringWithUTF8String:cfg->encoder_id]
        : @"com.apple.videotoolbox.videoencoder.hevc.vcp";
    if (outOK) *outOK = NO;

    /* Step 1: Pre-encode a closed GOP at nominal 30 fps (SW HEVC encoder by default so 4K
     * succeeds without hitting Iris 3.0's 4K120 encode cap), then re-time decode to 120 fps. */
    EncodeCollector *encCol = [[EncodeCollector alloc] init];
    VTCompressionSessionRef enc = NULL;
    NSMutableDictionary *encSpec = [NSMutableDictionary dictionary];
    encSpec[(id)kVTVideoEncoderSpecification_EncoderID] = gopEncoderID;
    OSType encPixFmt = tenBit
        ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
        : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    NSDictionary *encPbAttrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(encPixFmt),
        (id)kCVPixelBufferWidthKey: @(width),
        (id)kCVPixelBufferHeightKey: @(height),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{}
    };
    OSStatus err = VTCompressionSessionCreate(
        kCFAllocatorDefault, width, height, kCMVideoCodecType_HEVC,
        encSpec.count ? (__bridge CFDictionaryRef)encSpec : NULL, (__bridge CFDictionaryRef)encPbAttrs, kCFAllocatorDefault,
        encode_output_cb, (__bridge void *)encCol, &enc);
    if (err != noErr || !enc) {
        if (enc) CFRelease(enc);
        return @{
            @"mode": modeName, @"ok": @NO, @"stage": @"encode_create",
            @"status": @(err), @"gop_encoder_id": gopEncoderID,
            @"frames": @(total), @"warmup": @(warmup), @"measured": @(measured)
        };
    }

    int64_t bitrateBps = (int64_t)cfg->bitrate_mbps * 1000LL * 1000LL;
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_RealTime, kCFBooleanFalse);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@(encFps));
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)@(gopLen));
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@(bitrateBps));
    err = VTSessionSetProperty(enc, kVTCompressionPropertyKey_ProfileLevel,
                               tenBit ? kVTProfileLevel_HEVC_Main10_AutoLevel : kVTProfileLevel_HEVC_Main_AutoLevel);
    if (err == noErr) err = VTCompressionSessionPrepareToEncodeFrames(enc);
    if (err != noErr) {
        VTCompressionSessionInvalidate(enc);
        CFRelease(enc);
        return @{@"mode": modeName, @"ok": @NO, @"stage": @"profile", @"status": @(err)};
    }

    CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(enc);
    uint64_t encT0 = monotonic_ns();
    for (int i = 0; i < gopLen; i++) {
        CVPixelBufferRef pb = NULL;
        CVReturn cvr = (!tenBit && pool)
            ? CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb)
            : kCVReturnError;
        if (pb && CVPixelBufferGetPixelFormatType(pb) != encPixFmt) {
            CVPixelBufferRelease(pb);
            pb = NULL;
        }
        if (cvr != kCVReturnSuccess || !pb) {
            cvr = CVPixelBufferCreate(kCFAllocatorDefault, (size_t)width, (size_t)height,
                                      encPixFmt, (__bridge CFDictionaryRef)encPbAttrs, &pb);
        }
        if (cvr != kCVReturnSuccess || !pb) {
            @synchronized(encCol) { encCol.errors += 1; }
            continue;
        }
        if (tenBit) fill_test_pixel_buffer_x420(pb, i);
        else fill_test_pixel_buffer(pb, i);
        CMTime pts = CMTimeMake(i, encFps);
        CMTime dur = CMTimeMake(1, encFps);
        NSDictionary *fProps = (i == 0)
            ? @{ (id)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES }
            : nil;
        OSStatus er = VTCompressionSessionEncodeFrame(
            enc, pb, pts, dur, (__bridge CFDictionaryRef)fProps, NULL, NULL);
        CVPixelBufferRelease(pb);
        if (er != noErr) {
            @synchronized(encCol) { encCol.errors += 1; }
        }
    }
    OSStatus finErr = VTCompressionSessionCompleteFrames(enc, kCMTimeInvalid);
    uint64_t encT1 = monotonic_ns();
    VTCompressionSessionInvalidate(enc);
    CFRelease(enc);

    if (finErr != noErr || encCol.errors > 0 || encCol.droppedFrames || encCol.packets.count != (NSUInteger)gopLen) {
        return @{
            @"mode": modeName, @"ok": @NO, @"stage": @"encode_gop",
            @"status": @(finErr), @"gop_encoded": @(encCol.packets.count),
            @"encode_errors": @(encCol.errors)
        };
    }

    NSArray<EncodedPacket *> *gop = encCol.packets;
    const NSUInteger gopCount = gop.count;
    CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(gop[0].sampleBuffer);
    if (!fmt) {
        return @{ @"mode": modeName, @"ok": @NO, @"stage": @"format_desc" };
    }

    MuyuHvcc hvcc = compressed_hevc_format(fmt);
    const int wantedBits = tenBit ? 10 : 8;
    for (EncodedPacket *packet in gop) {
        CMFormatDescriptionRef current = CMSampleBufferGetFormatDescription(packet.sampleBuffer);
        MuyuHvcc actual = current == fmt ? hvcc : compressed_hevc_format(current);
        if (!muyu_hvcc_matches(actual, wantedBits)) {
            return @{@"mode": modeName, @"ok": @NO, @"stage": @"gop_bit_depth",
                     @"requested_depth": @(wantedBits), @"hvcc_profile_idc": @(actual.profile),
                     @"hvcc_bit_depth_luma": @(actual.luma), @"hvcc_bit_depth_chroma": @(actual.chroma),
                     @"hvcc_chroma_format": @(actual.sampling)};
        }
    }

    /* Step 2: Create HW decode session with Dpba-aligned IOSurface destination attributes
     * (must include ExtendedPixelsBottom to match VideoDirectAttributes.h uvOffset/rawBytes). */
    OSType decPixFmt = tenBit
        ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
        : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CeilingCollector *col = [[CeilingCollector alloc] init];
    if (!col || !muyu_delivery_init(&col->delivery, (size_t)total,
                                    (MuyuOutputSpec){(size_t)width, (size_t)height, decPixFmt})) {
        return @{ @"mode": modeName, @"ok": @NO, @"stage": @"alloc" };
    }
    col.warmupFrames = warmup;
    col.inflightSem = dispatch_semaphore_create(maxInflight);

    VTDecompressionOutputCallbackRecord decCB = {
        .decompressionOutputCallback = ceiling_output_cb,
        .decompressionOutputRefCon = (__bridge void *)col
    };
    int rowAlign = tenBit ? 256 : 128;
    int extBottom = ((height + 31) & ~31) - height;
    NSMutableDictionary *destAttrs = [@{
        (id)kCVPixelBufferPixelFormatTypeKey: @(decPixFmt),
        (id)kCVPixelBufferBytesPerRowAlignmentKey: @(rowAlign),
        (id)kCVPixelBufferPlaneAlignmentKey: @(4096),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{}
    } mutableCopy];
    if (extBottom > 0) {
        destAttrs[(id)kCVPixelBufferExtendedPixelsBottomKey] = @(extBottom);
    }
    NSDictionary *decSpec = cfg->no_hw_spec
        ? nil
        : @{ (id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @YES };
    VTDecompressionSessionRef dec = NULL;
    uint64_t createStart = monotonic_ns();
    OSStatus derr = VTDecompressionSessionCreate(
        kCFAllocatorDefault, fmt, (__bridge CFDictionaryRef)decSpec,
        (__bridge CFDictionaryRef)destAttrs, &decCB, &dec);
    uint64_t createNs = monotonic_ns() - createStart;
    if (derr != noErr || !dec) {
        if (dec) CFRelease(dec);
        return @{
            @"mode": modeName, @"ok": @NO, @"stage": @"decode_create",
            @"status": @(derr)
        };
    }

    BOOL decHwPropOK = NO;
    BOOL decHwUsed = read_session_bool_prop(
        dec, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, &decHwPropOK);

    /* Step 3: Decode total frames continuously looping the pre-encoded IDR-aligned GOP,
     * paced by inflightSem so we saturate prefetch=6 without overflowing Credits=8. */
    const int midIdx = warmup + measured / 2;
    NSDictionary *vtpvMid = nil;
    OSStatus decodeStatus = noErr;
    OSStatus firstSyncError = noErr;
    size_t sessionErrors = 0;
    int submittedCount = 0;
    VTDecodeFrameFlags decFlags = kVTDecodeFrame_EnableAsynchronousDecompression;

    for (int i = 0; i < total; i++) {
        if (dispatch_semaphore_wait(col.inflightSem, dispatch_time(DISPATCH_TIME_NOW, 10LL * NSEC_PER_SEC)) != 0) {
            ++sessionErrors;
            if (firstSyncError == noErr) firstSyncError = -12911;
            if (decodeStatus == noErr) decodeStatus = -12911;
            break;
        }
        submittedCount = i + 1;
        EncodedPacket *src = gop[(NSUInteger)i % gopCount];
        CMSampleTimingInfo timing = {
            .duration = CMTimeMake(1, fps),
            .presentationTimeStamp = CMTimeMake(i, fps),
            .decodeTimeStamp = CMTimeMake(i, fps)
        };
        CMSampleBufferRef sb = NULL;
        OSStatus cr = CMSampleBufferCreateCopyWithNewTiming(
            kCFAllocatorDefault, src.sampleBuffer, 1, &timing, &sb);
        if (cr != noErr || !sb) {
            if (sb) CFRelease(sb);
            if (firstSyncError == noErr) firstSyncError = cr;
            if (decodeStatus == noErr) decodeStatus = cr;
            ceiling_release_slot(col, i, MUYU_SYNC_ERROR);
            continue;
        }
        muyu_delivery_submit(&col->delivery, (size_t)i, monotonic_ns());
        VTDecodeInfoFlags flagsOut = 0;
        OSStatus dr = VTDecompressionSessionDecodeFrame(
            dec, sb, decFlags, (void *)(uintptr_t)i, &flagsOut);
        CFRelease(sb);
        if (dr != noErr) {
            if (firstSyncError == noErr) firstSyncError = dr;
            if (decodeStatus == noErr) decodeStatus = dr;
            ceiling_release_slot(col, i, MUYU_SYNC_ERROR);
        } else if (flagsOut & kVTDecodeInfo_FrameDropped) {
            ceiling_release_slot(col, i, MUYU_DROPPED);
        }
        if (i == midIdx) {
            vtpvMid = query_vtpv_counters();
        }
    }
    uint64_t waitStart = monotonic_ns();
    OSStatus werr = VTDecompressionSessionWaitForAsynchronousFrames(dec);
    uint64_t waitNs = monotonic_ns() - waitStart;
    if (werr != noErr) {
        ++sessionErrors;
        if (decodeStatus == noErr) decodeStatus = werr;
    }

    BOOL postHwPropOK = NO;
    BOOL postHwUsed = read_session_bool_prop(
        dec, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, &postHwPropOK);
    if (postHwPropOK) {
        decHwPropOK = YES;
        decHwUsed = postHwUsed;
    }
    if (!vtpvMid) vtpvMid = query_vtpv_counters();
    if (outMid) *outMid = vtpvMid;

    uint64_t invalidateStart = monotonic_ns();
    VTDecompressionSessionInvalidate(dec);
    CFRelease(dec);
    uint64_t invalidateNs = monotonic_ns() - invalidateStart;
    for (int j = 0; j < submittedCount; j++) ceiling_release_slot(col, j, 0);
    MuyuDeliveryStats stats = muyu_delivery_stats(&col->delivery, (size_t)warmup);
    int32_t firstCbError = atomic_load_explicit(&col->firstCbError, memory_order_relaxed);
    size_t totalErrors = stats.errors + sessionErrors;

    NSDictionary *vtpvAfter = query_vtpv_counters();
    long long zcHitsDelta = counter_delta(vtpvBefore, vtpvAfter, @"piano-video-vt-zc-hits");
    long long zcMissesDelta = counter_delta(vtpvBefore, vtpvAfter, @"piano-video-vt-zc-misses");
    long long vtpvDropDelta = counter_delta(vtpvBefore, vtpvAfter, @"piano-video-vt-dropped");
    long long vtpvErrDelta = counter_delta(vtpvBefore, vtpvAfter, @"piano-video-vt-errors");
    id oppMid = vtpvMid[@"piano-video-vt-opp-mhz"];
    id oppAfter = vtpvAfter[@"piano-video-vt-opp-mhz"];
    id oppVal = ([oppMid isKindOfClass:[NSNumber class]] && [oppMid intValue] > 0) ? oppMid : oppAfter;
    id ackUsVal = vtpvAfter[@"piano-video-vt-avg-ack-us"];
    id ackMsVal = vtpvAfter[@"piano-video-vt-avg-ack-ms"];
    id prefetchVal = vtpvMid[@"piano-video-vt-prefetch-depth"] ?: vtpvAfter[@"piano-video-vt-prefetch-depth"];

    BOOL ok = (decodeStatus == noErr && totalErrors == 0 && stats.complete &&
               vtpvErrDelta == 0 && vtpvDropDelta == 0 && decHwPropOK && decHwUsed &&
               col.hasIOSurface && col.surfaceFormat == decPixFmt);
    if (outOK) *outOK = ok;

    NSMutableDictionary *res = [@{
        @"mode": modeName,
        @"ok": @(ok),
        @"width": @(width),
        @"height": @(height),
        @"fps_metadata": @(fps),
        @"gop_encode_fps": @(encFps),
        @"gop_encoder_id": gopEncoderID,
        @"ceiling_inflight": @(maxInflight),
        @"ten_bit": @(tenBit != 0),
        @"hvcc_profile_idc": @(hvcc.profile),
        @"hvcc_bit_depth_luma": @(hvcc.luma),
        @"hvcc_bit_depth_chroma": @(hvcc.chroma),
        @"hvcc_chroma_format": @(hvcc.sampling),
        @"gop_frames": @(gopCount),
        @"gop_encode_seconds": @((double)(encT1 - encT0) / 1e9),
        @"hw_decoder_used": @(decHwUsed),
        @"hw_decoder_prop_ok": @(decHwPropOK),
        @"decode_status": @(decodeStatus),
        @"first_sync_error": @(firstSyncError),
        @"first_cb_error": @(firstCbError),
        @"frames_requested": @(total),
        @"warmup_frames": @(warmup),
        @"delivery": delivery_evidence(&stats),
        @"session_create_ms": @((double)createNs / 1e6),
        @"submit_to_first_output_ms": @(stats.firstMs),
        @"submit_to_last_output_ms": @(stats.lastMs),
        @"wait_for_frames_ms": @((double)waitNs / 1e6),
        @"session_invalidate_ms": @((double)invalidateNs / 1e6),
        @"measured_frames": @(stats.measured),
        @"decoded_frames": @(stats.delivered),
        @"dropped_frames": @(stats.drops),
        @"decode_errors": @(totalErrors),
        @"vtpv_dropped_delta": @(vtpvDropDelta),
        @"vtpv_errors_delta": @(vtpvErrDelta),
        @"steady_seconds": @(stats.seconds),
        @"steady_fps": @(stats.fps),
        @"frame_p50_ms": @(stats.frameP50),
        @"frame_p95_ms": @(stats.frameP95),
        @"frame_max_ms": @(stats.frameMax),
        @"latency_p50_ms": @(stats.latencyP50),
        @"latency_p95_ms": @(stats.latencyP95),
        @"latency_max_ms": @(stats.latencyMax),
        @"zc_hits_delta": @(zcHitsDelta),
        @"zc_misses_delta": @(zcMissesDelta),
        @"surface_is_iosurface": @(col.hasIOSurface),
        @"surface_format": fourcc_string(col.surfaceFormat),
        @"surface_planes": @(col.surfacePlanes),
        @"surface_p0_stride": @(col.surfaceP0Stride),
        @"surface_p0_align_mod_4k": @(col.surfaceP0Align),
        @"surface_uv_offset": @(col.surfaceUvOffset)
    } mutableCopy];
    if (oppVal) res[@"opp_mhz"] = oppVal;
    if (ackUsVal) res[@"avg_ack_us"] = ackUsVal;
    if (ackMsVal) res[@"avg_ack_ms"] = ackMsVal;
    if (prefetchVal) res[@"prefetch_depth"] = prefetchVal;
    return res;
}

static NSDictionary *run_decode_ceiling(const vt_config_t *cfg, NSDictionary *vtpvBefore,
                                        NSDictionary **outMid, BOOL *outOK) {
    const int gopMax = (cfg->gop > 0 && cfg->gop <= 30) ? cfg->gop : 15;
    const int maxInflight = cfg->ceiling_inflight > 0 ? cfg->ceiling_inflight : 6;
    return run_decode_ceiling_params(cfg, cfg->width, cfg->height, 120,
                                     cfg->ceiling_frames, cfg->ceiling_warmup,
                                     maxInflight, cfg->ceiling_10bit ? 1 : 0, gopMax,
                                     vtpvBefore, outMid, outOK);
}

/* --------------------------------------------------------------------------
 * Embedded 4K (3840x2160) 15-frame (1I+14P) synthetic testsrc IVF bitstreams
 * for self-contained silicon VP9 / AV1 HW decode benchmarking.
 *
 * VP9 (vp09): Profile 0, Level 5.0, 8-bit 4:2:0, 1 key + 14 inter frames
 *   ffmpeg -f lavfi -i testsrc=s=3840x2160:r=30:d=0.5 -frames:v 15 -pix_fmt yuv420p
 *     -c:v libvpx-vp9 -profile:v 0 -level 5.0 -b:v 8M -crf 36 -g 15 -keyint_min 15
 *     -lag-in-frames 0 -auto-alt-ref 0 -row-mt 1 -cpu-used 8 -deadline realtime -f ivf
 *   Total packet payload: 71,486 B (~1.14 Mbps @ 30fps).
 *
 * AV1 (av01): Main Profile 0, Level 5.0, 8-bit 4:2:0, low-delay 1 key + 14 inter frames
 *   ffmpeg -f lavfi -i testsrc=s=3840x2160:r=30:d=0.5 -frames:v 15 -pix_fmt yuv420p
 *     -c:v libsvtav1 -preset 12 -crf 40 -g 15
 *     -svtav1-params lp=4:keyint=15:pred-struct=1:lookahead=0:hierarchical-levels=0:enable-overlays=0:scd=0
 *     -f ivf
 *   Total packet payload: 34,145 B (~0.55 Mbps @ 30fps).
 *
 * Clean-room note: raw synthetic test bitstream data only (no GPL source code).
 * -------------------------------------------------------------------------- */
static const char kEmbeddedVp9_4K_IvfB64[] =
    "REtJRgAAIABWUDkwAA9wCB4AAAABAAAADwAAAAAAAAA6mwAAAAAAAAAAAACCSYNCAO/whvYQOCQcGMAcAlBQZvX/6v7t//Bf8Z+r"
    "/w//l/1/x/+L//t+//rvxfN9+h/d/1v6P6P+f/yPve/e3/T9w37/sP93pvTfeX/d/7z/tvum/Z+T/l/t73e7i+P/2n3N/6H+9nx/"
    "4vtj8n3KEV8/5r7+pt15498PrXsfab6/1r6L139iaj91bmHVPac1TtIfzniX7fensd3Vr8pf9U97+B07+f8mf3LpGd1+x/qn97/y"
    "f9p/D9p+kdO3d+/uK+o94L/qfOy//77w3+1/6H9Psfr/4/o/2Xuiu+60Yiv+ex/D9d07rXbP/z/S8PvNu76vq/0qT354FRPPM3Qb"
    "0/UfUe63v/hOOt9b4dY+j/9v+L/+X4umfK9938X/0vyfyf/7/j+Z/8HqPqPno8IPX4cr51Y+n/zAAAAAEEFrQ///XyQbaFUYCkRm"
    "Yh8dRgiafIzL//wlmCiubn4AzeYRoqBpK3hupBrcqKTIfqjwcV9lPIBPqx4q9D2kkXkuEJOJG5M8VhEc+yPSqLH7pJF5C7qAC+du"
    "PFXoe0kkzC77qVI3JnisIvDdVZfRY/dJIvJcIScSNyZ4rCI59kelUWP3SSLyF3UAF87ceKvQ9pJJmF33UqRuTPFYReG6qy+ix+6S"
    "ReS4Qk4kbkzxWES5D3LwWjUXy9iGXE9WKxxDDmbEMu8CEsgqiS1yh3jsE3tR8FOcGlo/NZ14jo0pn4WJYn6xy1SrRSJi75YZB/hD"
    "Tkp3rJo2M648u/4hDUjYowEf3oZdcmUHD7iMs/D4ZJwSxEpT7x3+O8eC3bD+bpn8ZsQkoiM7nze/TzJmT08hkH8cdKm+n/hOc3dB"
    "N66oZPduXGlAeF2Lu3OxrsRbp+FgUlcZ9dUOPmuKJhj1S3YYOFmJUDXckmFUcBOJa+GwZfuj2MDJC1xAGDyW7fV1qPrpaHMWW51+"
    "7LxzMMHuLYja9f1Y4vQUQtgFYBaEfvpzqJRkYDqLvDzbxb/Ev+QANacunJO0EzJXRxPV1fNL6+uhys88NVXHQCe3hIeTJk6T0U3D"
    "Bt2+k7at1qkZRJj/JEoTzy3wHIk9NfS0VeXNXM2dPd5Gfl2Yukzoh9Ius+8gsRsWeJEEyuDmLLiXi9ode0DMqcvXCIqbFXPZvcHB"
    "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"
    "kzeh97V/YZUbtFvJAxhAYCbE2gDEztPbOmW+RNGDVr+S5pk/4TmGNWgT59DmF2NKIxqH9QySMKC+i1DJgRDSlV0QyHqrazYIfL6m"
    "z69qcwKFOesYY1tg4+eabKVdtWv6uH9d5n8Gwj6tqP999HBerX9qN4r4RC7vpZzyJXOs0XNeGeNlDszd60Io0FYaJfsbkFf7D331"
    "sRXfeV4CHiVWn/kQTJPKrofrZ7d0isCCr0Pq45ar2n/PX3w3wAX2fqbn2Jfr/PrRX3x5+UhmiMXM36uxiSDAFbZmtWQ/2FqD2Lov"
    "9tOWH+iaG0u78JdSxFg6nN8/dgCqjJKZdktkLpbnYRHO3Hir0aOPzRMQu1a0bk0yE5pYhJKTaj4xRpuz614hgAAADKNsW//+bgOc"
    "5KNHm5ztEbzLQqLPSv/+bgOc5KNHm5ztEbzLQqLPSOg587v85eP32iKN2RzDgflNke65rCe4+2rVDsf4bXW0zLLYJ1TMMglmPIak"
    "asBZgJhQfxb0UomGG6lSNyaV9dbSscpioOBNpJF5C7VrRv1FB/FbLP4qnKlSNyZ4rCI588Lznub1/iqcqVI3JnisIjnzwvOe5vX+"
    "KpypUjcmeKwiOfPC857m9f4qnKlSNyZ4rCI588Lznub1/iqcqVI3JnisIjnzwvOe5vX+KpypUjcmeKwiOfPC857m9f4qnKlSNyZ4"
    "rCI588Lznub1/iqcqVI3JnisIjnzwvOe5vX+KpypUjcmeKwiOfPC857m9f4qnKlSNyZ4rCI588Lznub1/iqcqVI3JnisIjnzwvOe"
    "5vX+KpypUjcmeKwiOfPC857m9f4qnKlSNyZ4rCI588Lznub1/iqcqVI3JnisIjnzwvOe5vX+KpypUjcmeKwiOfPC857m9f4qnKlS"
    "NyZ4rCI588Lznub1/iqcqVI3JnisIjnzwvOe5vX+KpypUjcmeKwiOfPC857m9f4qnKlSNyZ4rCI588Lznub1/iqcqVI3JnisIjnz"
    "wvOe5vX+KpypUjcmeKwiOfPC857m9f4qnKlSNyZ4rCI6Arjh/sUeRQ+F51hmBmNf//6sp3eP/+J/uDm535bwArY/3zxReF9pQwrT"
    "Tf5bwArY/308Z9MhtzbuQZVhvEkR/3Yf/XRgzo9NowXwFp//VtvGqbvlbCpBW3iZUha1vjBBhBn1gluDpEy/B6f21S2Sfc4ofkv1"
    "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";

static const char kEmbeddedAv1_4K_IvfB64[] =
    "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"
    "4YHLJhCoeg==";

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static BOOL av1_read_leb128(const uint8_t *p, size_t n, size_t *at, uint64_t *val) {
    *val = 0;
    for (int i = 0; i < 8; i++) {
        if (*at >= n) return NO;
        uint8_t b = p[(*at)++];
        *val |= (uint64_t)(b & 0x7fu) << (i * 7);
        if (!(b & 0x80u)) return YES;
    }
    return NO;
}

static NSData *av1_build_av1c_from_frame0(const uint8_t *p, size_t n) {
    size_t at = 0;
    const uint8_t *seqPtr = NULL;
    size_t seqLen = 0;
    while (at < n) {
        size_t st = at;
        uint8_t h = p[at++];
        if (h & 0x80u) return nil;
        uint8_t type = (h >> 3) & 0x0fu;
        BOOL hasExt = (h & 0x04u) != 0;
        BOOL hasSize = (h & 0x02u) != 0;
        if (!hasSize) return nil;
        if (hasExt) {
            if (at >= n) return nil;
            at++;
        }
        uint64_t payLen = 0;
        if (!av1_read_leb128(p, n, &at, &payLen) || payLen > n - at) return nil;
        at += (size_t)payLen;
        if (type == 1 && !seqPtr) {
            seqPtr = p + st;
            seqLen = at - st;
            break;
        }
    }
    /* Default 4-byte Main Profile 0, Level 5.0 (0x0c), 8-bit 4:2:0 av1C header + real SeqHdr OBU. */
    uint8_t hdr[4] = { 0x81, 0x0c, 0x0c, 0x00 };
    NSMutableData *out = [NSMutableData dataWithBytes:hdr length:sizeof(hdr)];
    if (seqPtr && seqLen > 0) {
        [out appendBytes:seqPtr length:seqLen];
    }
    return out;
}

static NSString *ivf_reference_id(CMVideoCodecType codec) {
    if (codec == kCMVideoCodecType_VP9) return @"b0c9e8dab985fde251250755f6fd9c72eab2b0081a41fd5c0477d6da8c8e1a86";
    if (codec == kCMVideoCodecType_AV1) return @"3df75334fd0e40dd44f235be19d6a052d93693dc47535b485671c986b636b2f1";
    return nil;
}

static NSString *ivf_digest_text(const uint8_t bytes[CC_SHA256_DIGEST_LENGTH]) {
    char text[2*CC_SHA256_DIGEST_LENGTH+1];
    for (size_t i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) snprintf(text+2*i, 3, "%02x", bytes[i]);
    return [NSString stringWithUTF8String:text];
}

// Bind both the unmodified IVF and its sparse plane samples before starting
// a session. A changed reference must not turn a wrong decode into a pass.
static BOOL ivf_reference_matches(NSData *ivf, NSData *ref, CMVideoCodecType codec) {
    if (!ivf_reference_id(codec) || ref.length != MUYU_IVF_REFERENCE ||
        ivf.length < 32 || ivf.length > UINT32_MAX) return NO;
    const char *tag = codec == kCMVideoCodecType_VP9 ? "VP90" : "AV01";
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    if (!CC_SHA256(ivf.bytes, (CC_LONG)ivf.length, digest) ||
        !muyu_ivf_header(ref.bytes, ref.length, tag, digest) ||
        !CC_SHA256(ref.bytes, (CC_LONG)ref.length, digest)) return NO;
    return [ivf_reference_id(codec) isEqualToString:ivf_digest_text(digest)];
}

static NSDictionary *ivf_sample_evidence(CeilingCollector *col, CMVideoCodecType codec,
                                         const MuyuDeliveryStats *delivery) {
    const size_t count = col->delivery.count;
    const MuyuIVFStats s = muyu_ivf_stats(col->ivfSamples, count);
    return @{
        @"version": @1, @"passed": s.passed && delivery->complete ? @YES : @NO, @"full_frame_verified": @NO,
        @"source_sha256": ivf_digest_text((const uint8_t *)col->ivfReference.bytes + 24),
        @"reference_sha256": ivf_reference_id(codec),
        @"reference_frames": @(MUYU_IVF_FRAMES), @"loops": @(count/MUYU_IVF_FRAMES),
        @"loop_boundaries_matched": @(s.boundaries), @"compared_frames": @(s.compared),
        @"matched_frames": @(s.matched), @"missing_frames": @(s.missing),
        @"read_errors": @(s.readErrors), @"pts_errors": @(s.ptsErrors),
        @"sampled_luma_values": @(s.compared*MUYU_IVF_SITES*4),
        @"sampled_chroma_pairs": @(s.compared*MUYU_IVF_SITES),
        @"matching_luma_frames": @(s.lumaMatched), @"matching_cb_frames": @(s.cbMatched),
        @"matching_cr_frames": @(s.crMatched), @"luma_mismatches": @(s.badY),
        @"cb_mismatches": @(s.badCb), @"cr_mismatches": @(s.badCr),
        @"swapped_uv_frames": @(s.swapped), @"wrong_phase_frames": @(s.wrongPhase),
        @"previous_phase_frames": @(s.previousPhase), @"first_bad_index": @(s.firstBad),
        @"first_observed_phase": @(s.firstActualPhase)
    };
}

static NSDictionary *ivf_sample_report(NSDictionary *result, NSDictionary *evidence) {
    // CPU locks invalidate timing comparisons. Copy only diagnostic fields
    // so a future benchmark metric cannot silently enter a sample report.
    NSMutableDictionary *out = [@{@"timing_excluded": @YES, @"sample_verification": evidence} mutableCopy];
    for (NSString *key in @[@"mode", @"ok", @"width", @"height", @"fps_metadata", @"inflight",
            @"gop_frames", @"gop_payload_bytes", @"hw_decoder_used", @"hw_decoder_prop_ok",
            @"decode_status", @"first_sync_error", @"first_cb_error", @"frames_requested",
            @"warmup_frames", @"delivery", @"decoded_frames", @"dropped_frames", @"decode_errors",
            @"zc_hits_delta", @"zc_misses_delta", @"vp9_frames_delta", @"av1_frames_delta",
            @"vtpv_dropped_delta", @"vtpv_errors_delta", @"surface_is_iosurface", @"surface_format",
            @"surface_planes", @"surface_p0_stride", @"surface_p0_align_mod_4k", @"surface_uv_offset"]) {
        if (result[key]) out[key] = result[key];
    }
    return out;
}

static NSDictionary *run_ivf_decode_bench(NSString *label, CMVideoCodecType codec,
                                          const char *atomKey, const char *embeddedB64,
                                          const char *externalPath, const vt_config_t *cfg,
                                          NSDictionary *vtpvBefore, BOOL *outOK) {
    if (outOK) *outOK = NO;
    NSData *ivfData = nil;
    NSString *streamSource = nil;
    if (externalPath && externalPath[0] != '\0') {
        NSString *p = [NSString stringWithUTF8String:externalPath];
        ivfData = [NSData dataWithContentsOfFile:p];
        streamSource = cfg->ivf_samples ? @"motion fixture" : [NSString stringWithFormat:@"external:%@", p];
    } else {
        NSString *b64 = [NSString stringWithUTF8String:embeddedB64];
        ivfData = [[NSData alloc] initWithBase64EncodedString:b64 options:0];
        streamSource = @"embedded-15f-4k-synthetic-testsrc-gop";
    }
    if (!ivfData || ivfData.length < 32) {
        return @{ @"mode": label, @"ok": @NO, @"stage": @"load_ivf", @"stream_source": streamSource ?: @"?" };
    }
    NSData *reference = nil;
    if (cfg->ivf_samples) {
        reference = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:cfg->ivf_samples]];
        if (!ivf_reference_matches(ivfData, reference, codec)) {
            return @{ @"mode": label, @"ok": @NO, @"stage": @"ivf_reference" };
        }
    }
    const uint8_t *raw = (const uint8_t *)ivfData.bytes;
    const size_t rawLen = ivfData.length;
    if (memcmp(raw, "DKIF", 4) != 0) {
        return @{ @"mode": label, @"ok": @NO, @"stage": @"ivf_magic", @"stream_source": streamSource };
    }
    const uint16_t hdrLen = rd_le16(raw + 6);
    const int width = (int)rd_le16(raw + 12);
    const int height = (int)rd_le16(raw + 14);
    const uint32_t tbNum = rd_le32(raw + 16);
    const uint32_t tbDen = rd_le32(raw + 20);
    const int fps = (tbDen > 0 && tbNum > 0) ? (int)(tbNum / tbDen) : 30;
    const int effFps = (fps >= 1 && fps <= 240) ? fps : 30;

    if (hdrLen < 32 || hdrLen >= rawLen || width < 64 || height < 64) {
        return @{ @"mode": label, @"ok": @NO, @"stage": @"ivf_header", @"stream_source": streamSource };
    }

    NSMutableArray<NSData *> *packets = [NSMutableArray array];
    size_t off = hdrLen;
    size_t totalGopBytes = 0;
    while (off + 12 <= rawLen) {
        uint32_t sz = rd_le32(raw + off);
        off += 12;
        if (sz == 0 || sz > rawLen - off) break;
        [packets addObject:[NSData dataWithBytes:raw + off length:sz]];
        totalGopBytes += sz;
        off += sz;
    }
    if (reference && (packets.count != MUYU_IVF_FRAMES || off != rawLen || width != MUYU_IVF_W ||
                      height != MUYU_IVF_H || effFps != MUYU_IVF_FPS)) {
        return @{ @"mode": label, @"ok": @NO, @"stage": @"ivf_sample_layout" };
    }
    if (packets.count == 0) {
        return @{ @"mode": label, @"ok": @NO, @"stage": @"ivf_empty", @"stream_source": streamSource };
    }

    VTRegisterSupplementalVideoDecoderIfAvailable(codec);
    NSData *extData = nil;
    if (codec == kCMVideoCodecType_AV1) {
        extData = av1_build_av1c_from_frame0((const uint8_t *)packets[0].bytes, packets[0].length);
    } else {
        /* MP4 vpcC FullBox: Profile 0, Level 5.0, 8-bit 4:2:0, BT.709 limited */
        static const uint8_t kVpcc[12] = {
            0x01, 0x00, 0x00, 0x00, 0x00, 0x32, 0x80, 0x01, 0x01, 0x01, 0x00, 0x00
        };
        extData = [NSData dataWithBytes:kVpcc length:sizeof(kVpcc)];
    }
    if (!extData || extData.length == 0) {
        return @{ @"mode": label, @"ok": @NO, @"stage": @"codec_config", @"stream_source": streamSource };
    }

    NSString *complexity = [NSString stringWithFormat:@"%lu-frame GOP (1I+%luP), %zu B payload (~%.2f Mbps @ %dfps), %@",
                            (unsigned long)packets.count,
                            (unsigned long)(packets.count > 0 ? packets.count - 1 : 0),
                            totalGopBytes,
                            ((double)totalGopBytes * 8.0 * effFps) / ((double)packets.count * 1e6),
                            effFps, streamSource];

    NSDictionary *extAtoms = @{ [NSString stringWithUTF8String:atomKey]: extData };
    NSDictionary *exts = @{ (id)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms: extAtoms };
    CMVideoFormatDescriptionRef fmt = NULL;
    OSStatus ferr = CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault, codec, width, height, (__bridge CFDictionaryRef)exts, &fmt);
    if (ferr != noErr || !fmt) {
        return @{
            @"mode": label, @"ok": @NO, @"stage": @"format_desc", @"status": @(ferr),
            @"width": @(width), @"height": @(height), @"stream_complexity": complexity
        };
    }

    const int total = cfg->codec_frames > 0 ? cfg->codec_frames : 180;
    const int warmupReq = cfg->warmup_override >= 0 ? cfg->warmup_override : (total >= 32 ? 30 : total - 2);
    const int warmup = warmupReq < total ? warmupReq : (total - 1);
    const int measured = total - warmup;
    const int maxInflight = cfg->inflight > 0 ? cfg->inflight : 4;
    const NSUInteger gopCount = packets.count;

    OSType decPixFmt = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CeilingCollector *col = [[CeilingCollector alloc] init];
    if (!col || !muyu_delivery_init(&col->delivery, (size_t)total,
                                    (MuyuOutputSpec){(size_t)width, (size_t)height, decPixFmt})) {
        CFRelease(fmt);
        return @{ @"mode": label, @"ok": @NO, @"stage": @"alloc" };
    }
    if (reference) {
        col->ivfReference = reference;
        col->ivfSamples = calloc((size_t)total, sizeof(*col->ivfSamples));
        if (!col->ivfSamples) {
            CFRelease(fmt);
            return @{ @"mode": label, @"ok": @NO, @"stage": @"ivf_sample_alloc" };
        }
    }
    col.warmupFrames = warmup;
    col.inflightSem = dispatch_semaphore_create(maxInflight);

    VTDecompressionOutputCallbackRecord decCB = {
        .decompressionOutputCallback = ceiling_output_cb,
        .decompressionOutputRefCon = (__bridge void *)col
    };
    int extBottom = ((height + 31) & ~31) - height;
    NSMutableDictionary *destAttrs = [@{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id)kCVPixelBufferBytesPerRowAlignmentKey: @(128),
        (id)kCVPixelBufferPlaneAlignmentKey: @(4096),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{}
    } mutableCopy];
    if (extBottom > 0) destAttrs[(id)kCVPixelBufferExtendedPixelsBottomKey] = @(extBottom);
    NSDictionary *decSpec = cfg->no_hw_spec
        ? nil
        : @{ (id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @YES };
    VTDecompressionSessionRef dec = NULL;
    uint64_t createStart = monotonic_ns();
    OSStatus derr = VTDecompressionSessionCreate(
        kCFAllocatorDefault, fmt, (__bridge CFDictionaryRef)decSpec,
        (__bridge CFDictionaryRef)destAttrs, &decCB, &dec);
    uint64_t createNs = monotonic_ns() - createStart;
    if (derr != noErr || !dec) {
        if (dec) CFRelease(dec);
        CFRelease(fmt);
        return @{
            @"mode": label, @"ok": @NO, @"stage": @"decode_create", @"status": @(derr),
            @"width": @(width), @"height": @(height), @"stream_complexity": complexity
        };
    }

    BOOL decHwPropOK = NO;
    BOOL decHwUsed = read_session_bool_prop(
        dec, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, &decHwPropOK);

    const int midIdx = warmup + measured / 2;
    NSDictionary *vtpvMid = nil;
    OSStatus decodeStatus = noErr;
    OSStatus firstSyncError = noErr;
    size_t sessionErrors = 0;
    int submittedCount = 0;

    for (int i = 0; i < total; i++) {
        if (dispatch_semaphore_wait(col.inflightSem, dispatch_time(DISPATCH_TIME_NOW, 10LL * NSEC_PER_SEC)) != 0) {
            ++sessionErrors;
            if (firstSyncError == noErr) firstSyncError = -12911;
            if (decodeStatus == noErr) decodeStatus = -12911;
            break;
        }
        submittedCount = i + 1;
        NSData *pkt = packets[(NSUInteger)i % gopCount];
        CMBlockBufferRef blockBuf = NULL;
        OSStatus br = CMBlockBufferCreateWithMemoryBlock(
            kCFAllocatorDefault, NULL, pkt.length, kCFAllocatorDefault, NULL, 0, pkt.length, 0, &blockBuf);
        if (br == noErr && blockBuf) {
            br = CMBlockBufferReplaceDataBytes(pkt.bytes, blockBuf, 0, pkt.length);
        }
        CMSampleBufferRef sb = NULL;
        if (br == noErr && blockBuf) {
            size_t sampleSize = pkt.length;
            CMSampleTimingInfo timing = {
                .duration = CMTimeMake(1, effFps),
                .presentationTimeStamp = CMTimeMake(i, effFps),
                .decodeTimeStamp = CMTimeMake(i, effFps)
            };
            br = CMSampleBufferCreateReady(kCFAllocatorDefault, blockBuf, fmt, 1, 1, &timing, 1, &sampleSize, &sb);
        }
        if (blockBuf) CFRelease(blockBuf);
        if (br != noErr || !sb) {
            if (sb) CFRelease(sb);
            if (firstSyncError == noErr) firstSyncError = br;
            if (decodeStatus == noErr) decodeStatus = br;
            ceiling_release_slot(col, i, MUYU_SYNC_ERROR);
            continue;
        }
        if (((NSUInteger)i % gopCount) != 0) {
            CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sb, true);
            if (atts && CFArrayGetCount(atts) > 0) {
                CFMutableDictionaryRef dict = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(atts, 0);
                if (dict) CFDictionarySetValue(dict, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
            }
        }
        muyu_delivery_submit(&col->delivery, (size_t)i, monotonic_ns());
        VTDecodeInfoFlags flagsOut = 0;
        OSStatus dr = VTDecompressionSessionDecodeFrame(
            dec, sb, kVTDecodeFrame_EnableAsynchronousDecompression, (void *)(uintptr_t)i, &flagsOut);
        CFRelease(sb);
        if (dr != noErr) {
            if (firstSyncError == noErr) firstSyncError = dr;
            if (decodeStatus == noErr) decodeStatus = dr;
            ceiling_release_slot(col, i, MUYU_SYNC_ERROR);
        } else if (flagsOut & kVTDecodeInfo_FrameDropped) {
            ceiling_release_slot(col, i, MUYU_DROPPED);
        }
        if (i == midIdx) vtpvMid = query_vtpv_counters();
    }
    uint64_t waitStart = monotonic_ns();
    OSStatus werr = VTDecompressionSessionWaitForAsynchronousFrames(dec);
    uint64_t waitNs = monotonic_ns() - waitStart;
    if (werr != noErr) {
        ++sessionErrors;
        if (decodeStatus == noErr) decodeStatus = werr;
    }

    BOOL postHwPropOK = NO;
    BOOL postHwUsed = read_session_bool_prop(
        dec, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, &postHwPropOK);
    if (postHwPropOK) {
        decHwPropOK = YES;
        decHwUsed = postHwUsed;
    }
    if (!vtpvMid) vtpvMid = query_vtpv_counters();
    uint64_t invalidateStart = monotonic_ns();
    VTDecompressionSessionInvalidate(dec);
    CFRelease(dec);
    uint64_t invalidateNs = monotonic_ns() - invalidateStart;
    CFRelease(fmt);
    for (int j = 0; j < submittedCount; j++) ceiling_release_slot(col, j, 0);
    MuyuDeliveryStats stats = muyu_delivery_stats(&col->delivery, (size_t)warmup);
    int32_t firstCbError = atomic_load_explicit(&col->firstCbError, memory_order_relaxed);
    size_t totalErrors = stats.errors + sessionErrors;

    NSDictionary *vtpvAfter = query_vtpv_counters();
    long long zcHitsDelta = counter_delta(vtpvBefore, vtpvAfter, @"piano-video-vt-zc-hits");
    long long zcMissesDelta = counter_delta(vtpvBefore, vtpvAfter, @"piano-video-vt-zc-misses");
    long long vtpvDropDelta = counter_delta(vtpvBefore, vtpvAfter, @"piano-video-vt-dropped");
    long long vtpvErrDelta = counter_delta(vtpvBefore, vtpvAfter, @"piano-video-vt-errors");
    long long vp9Delta = counter_delta(vtpvBefore, vtpvAfter, @"piano-video-vt-vp9-frames");
    long long av1Delta = counter_delta(vtpvBefore, vtpvAfter, @"piano-video-vt-av1-frames");
    id oppMid = vtpvMid[@"piano-video-vt-opp-mhz"];
    id oppAfter = vtpvAfter[@"piano-video-vt-opp-mhz"];
    id oppVal = ([oppMid isKindOfClass:[NSNumber class]] && [oppMid intValue] > 0) ? oppMid : oppAfter;

    BOOL ok = (decodeStatus == noErr && totalErrors == 0 && stats.complete &&
               vtpvErrDelta == 0 && vtpvDropDelta == 0 && decHwPropOK && decHwUsed &&
               col.hasIOSurface && col.surfaceFormat == decPixFmt);
    NSDictionary *sampleEvidence = nil;
    if (reference) {
        sampleEvidence = ivf_sample_evidence(col, codec, &stats);
        ok = ok && [sampleEvidence[@"passed"] boolValue] && zcHitsDelta == total && zcMissesDelta == 0 &&
             vp9Delta == (codec == kCMVideoCodecType_VP9 ? total : 0) &&
             av1Delta == (codec == kCMVideoCodecType_AV1 ? total : 0) &&
             counter_delta(vtpvBefore, vtpvAfter, @"piano-video-vt-dec-frames-in") == total &&
             counter_delta(vtpvBefore, vtpvAfter, @"piano-video-vt-dec-frames") == total;
    }
    if (outOK) *outOK = ok;

    NSMutableDictionary *res = [@{
        @"mode": label,
        @"ok": @(ok),
        @"width": @(width),
        @"height": @(height),
        @"fps_metadata": @(effFps),
        @"inflight": @(maxInflight),
        @"gop_frames": @(gopCount),
        @"gop_payload_bytes": @(totalGopBytes),
        @"stream_complexity": complexity,
        @"hw_decoder_used": @(decHwUsed),
        @"hw_decoder_prop_ok": @(decHwPropOK),
        @"decode_status": @(decodeStatus),
        @"first_sync_error": @(firstSyncError),
        @"first_cb_error": @(firstCbError),
        @"frames_requested": @(total),
        @"warmup_frames": @(warmup),
        @"delivery": delivery_evidence(&stats),
        @"session_create_ms": @((double)createNs / 1e6),
        @"submit_to_first_output_ms": @(stats.firstMs),
        @"submit_to_last_output_ms": @(stats.lastMs),
        @"wait_for_frames_ms": @((double)waitNs / 1e6),
        @"session_invalidate_ms": @((double)invalidateNs / 1e6),
        @"measured_frames": @(stats.measured),
        @"decoded_frames": @(stats.delivered),
        @"dropped_frames": @(stats.drops),
        @"decode_errors": @(totalErrors),
        @"steady_seconds": @(stats.seconds),
        @"steady_fps": @(stats.fps),
        @"frame_p50_ms": @(stats.frameP50),
        @"frame_p95_ms": @(stats.frameP95),
        @"frame_max_ms": @(stats.frameMax),
        @"latency_p50_ms": @(stats.latencyP50),
        @"latency_p95_ms": @(stats.latencyP95),
        @"latency_max_ms": @(stats.latencyMax),
        @"zc_hits_delta": @(zcHitsDelta),
        @"zc_misses_delta": @(zcMissesDelta),
        @"vp9_frames_delta": @(vp9Delta),
        @"av1_frames_delta": @(av1Delta),
        @"vtpv_dropped_delta": @(vtpvDropDelta),
        @"vtpv_errors_delta": @(vtpvErrDelta),
        @"surface_is_iosurface": @(col.hasIOSurface),
        @"surface_format": fourcc_string(col.surfaceFormat),
        @"surface_planes": @(col.surfacePlanes),
        @"surface_p0_stride": @(col.surfaceP0Stride),
        @"surface_p0_align_mod_4k": @(col.surfaceP0Align),
        @"surface_uv_offset": @(col.surfaceUvOffset)
    } mutableCopy];
    if (oppVal) res[@"opp_mhz"] = oppVal;
    return sampleEvidence ? ivf_sample_report(res, sampleEvidence) : res;
}

static NSDictionary *run_hevc_10bit_enc_roundtrip(const vt_config_t *cfg, BOOL *outOK,
                                                   EncodedPacket **singleKey) {
    if (outOK) *outOK = NO;
    const int width = cfg->width;
    const int height = cfg->height;
    const int frames = cfg->frames;
    const int fps = cfg->fps;
    const int gop = cfg->gop;
    const int bitrateMbps = cfg->bitrate_mbps;

    EncodeCollector *encCol = [[EncodeCollector alloc] init];
    NSMutableDictionary *encSpec = [NSMutableDictionary dictionary];
    if (!cfg->no_hw_spec) {
        encSpec[(id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder] = @YES;
    }
    if (cfg->require_hw) {
        encSpec[(id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder] = @YES;
    }
    if (cfg->encoder_id && cfg->encoder_id[0] != '\0') {
        encSpec[(id)kVTVideoEncoderSpecification_EncoderID] = [NSString stringWithUTF8String:cfg->encoder_id];
    }
    NSDictionary *srcAttrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
        (id)kCVPixelBufferWidthKey: @(width),
        (id)kCVPixelBufferHeightKey: @(height),
        (id)kCVPixelBufferBytesPerRowAlignmentKey: @(256),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{}
    };
    VTCompressionSessionRef enc = NULL;
    OSStatus err = VTCompressionSessionCreate(
        kCFAllocatorDefault, width, height, kCMVideoCodecType_HEVC,
        (__bridge CFDictionaryRef)encSpec, (__bridge CFDictionaryRef)srcAttrs, kCFAllocatorDefault,
        encode_output_cb, (__bridge void *)encCol, &enc);
    if (err != noErr || !enc) {
        if (enc) CFRelease(enc);
        return @{
            @"mode": cfg->hevc_encode_only ? @"main10-encode-only" : @"hevc-10bit-enc",
            @"ok": @NO, @"stage": @"encode_create",
            @"encode_status": @(err), @"width": @(width), @"height": @(height)
        };
    }

    OSStatus profSt = VTSessionSetProperty(enc, kVTCompressionPropertyKey_ProfileLevel,
                                           kVTProfileLevel_HEVC_Main10_AutoLevel);
    int64_t bitrateBps = (int64_t)bitrateMbps * 1000LL * 1000LL;
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_RealTime, kCFBooleanFalse);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@(fps));
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)@(gop));
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@(bitrateBps));
    OSStatus prepSt = VTCompressionSessionPrepareToEncodeFrames(enc);

    BOOL encHwPropOK = NO;
    BOOL encHwUsed = read_session_bool_prop(
        enc, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, &encHwPropOK);
    NSString *encID = read_session_string_prop(enc, kVTCompressionPropertyKey_EncoderID) ?: @"";

    OSStatus encodeStatus = (profSt != noErr) ? profSt : prepSt;
    uint64_t encT0 = monotonic_ns();
    if (encodeStatus == noErr) {
        for (int i = 0; i < frames; i++) {
            CVPixelBufferRef pb = NULL;
            CVReturn cvr = CVPixelBufferCreate(kCFAllocatorDefault, (size_t)width, (size_t)height,
                                               kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
                                               (__bridge CFDictionaryRef)srcAttrs, &pb);
            if (cvr != kCVReturnSuccess || !pb) {
                @synchronized(encCol) { encCol.errors += 1; }
                continue;
            }
            fill_test_pixel_buffer_x420(pb, i);
            CMTime pts = CMTimeMake(i, fps);
            CMTime dur = CMTimeMake(1, fps);
            NSDictionary *fProps = (i % gop == 0) ? @{ (id)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES } : nil;
            OSStatus er = VTCompressionSessionEncodeFrame(
                enc, pb, pts, dur, (__bridge CFDictionaryRef)fProps, NULL, NULL);
            CVPixelBufferRelease(pb);
            if (er != noErr) {
                @synchronized(encCol) { encCol.errors += 1; }
                if (encodeStatus == noErr) encodeStatus = er;
            }
        }
        OSStatus finErr = VTCompressionSessionCompleteFrames(enc, kCMTimeInvalid);
        if (finErr != noErr && encodeStatus == noErr) encodeStatus = finErr;
    }
    uint64_t encT1 = monotonic_ns();

    BOOL postEncHwPropOK = NO;
    BOOL postEncHwUsed = read_session_bool_prop(
        enc, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, &postEncHwPropOK);
    if (postEncHwPropOK) { encHwPropOK = YES; encHwUsed = postEncHwUsed; }
    NSString *postEncID = read_session_string_prop(enc, kVTCompressionPropertyKey_EncoderID);
    if (postEncID) encID = postEncID;
    VTCompressionSessionInvalidate(enc);
    CFRelease(enc);

    double encSec = (double)(encT1 - encT0) / 1e9;
    double encFps = encSec > 0.0 ? (double)encCol.packets.count / encSec : 0.0;
    BOOL encOK = (encodeStatus == noErr && encCol.errors == 0 && encCol.droppedFrames == 0 &&
                  encCol.packets.count == (NSUInteger)frames);

    int hvccProfileIdc = -1;
    int hvccBitDepthLuma = -1;
    int hvccBitDepthChroma = -1;
    BOOL hvcc10OK = NO;
    NSInteger x420Frames = 0, fractionalFrames = 0;
    NSInteger matchingFrames = 0;
    uint64_t sampledLuma = 0, lumaError = 0;
    NSInteger matchingChroma = 0, lowCbFrames = 0, lowCrFrames = 0;
    uint64_t sampledPairs = 0, cbError = 0, crError = 0;
    OSStatus finishStatus = 0;
    double finishMs = 0;
    BOOL decOK = NO, decHwUsed = NO, decHwPropOK = NO;
    OSStatus decStatus = 0;
    NSInteger decodedFrames = 0, decErrors = 0;
    double decSec = 0.0, decFps = 0.0;

    if (encCol.packets.count > 0) {
        CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(encCol.packets[0].sampleBuffer);
        if (fmt) {
            MuyuHvcc actual = compressed_hevc_format(fmt);
            hvccProfileIdc = actual.profile;
            hvccBitDepthLuma = actual.luma;
            hvccBitDepthChroma = actual.chroma;
            hvcc10OK = muyu_hvcc_matches(actual, 10);
        }
        if (fmt && !cfg->hevc_encode_only) {
            DecodeCollector *decCol = [[DecodeCollector alloc] init];
            decCol->checkX420 = cfg->verify_x420;
            decCol->expectedWidth = (size_t)width;
            decCol->expectedHeight = (size_t)height;
            VTDecompressionOutputCallbackRecord decCB = {
                .decompressionOutputCallback = decode_output_cb,
                .decompressionOutputRefCon = (__bridge void *)decCol
            };
            int extBottom = ((height + 31) & ~31) - height;
            NSMutableDictionary *destAttrs = [@{
                (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
                (id)kCVPixelBufferBytesPerRowAlignmentKey: @(256),
                (id)kCVPixelBufferPlaneAlignmentKey: @(4096),
                (id)kCVPixelBufferIOSurfacePropertiesKey: @{}
            } mutableCopy];
            if (extBottom > 0) destAttrs[(id)kCVPixelBufferExtendedPixelsBottomKey] = @(extBottom);
            NSDictionary *decSpec = cfg->verify_x420
                ? @{ (id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES }
                : (cfg->no_hw_spec ? nil : @{ (id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @YES });
            VTDecompressionSessionRef dec = NULL;
            decStatus = VTDecompressionSessionCreate(
                kCFAllocatorDefault, fmt, (__bridge CFDictionaryRef)decSpec,
                (__bridge CFDictionaryRef)destAttrs, &decCB, &dec);
            if (decStatus == noErr && dec) {
                decHwUsed = read_session_bool_prop(
                    dec, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, &decHwPropOK);
                uint64_t decT0 = monotonic_ns();
                uintptr_t ticket = 0;
                for (EncodedPacket *pkt in encCol.packets) {
                    VTDecodeInfoFlags flagsOut = 0;
                    const BOOL finalAsync = cfg->async_finish && pkt == encCol.packets.lastObject;
                    VTDecodeFrameFlags flags = finalAsync ? kVTDecodeFrame_EnableAsynchronousDecompression : 0;
                    void *identity = cfg->verify_x420 ? (void *)(++ticket) : NULL;
                    OSStatus dr = VTDecompressionSessionDecodeFrame(dec, pkt.sampleBuffer, flags, identity, &flagsOut);
                    if (dr != noErr) {
                        atomic_fetch_add_explicit(&decCol->errors, 1, memory_order_relaxed);
                        if (decStatus == noErr) decStatus = dr;
                    }
                    if (finalAsync && dr == noErr) {
                        const uint64_t start = monotonic_ns();
                        finishStatus = VTDecompressionSessionFinishDelayedFrames(dec);
                        finishMs = (double)(monotonic_ns() - start) / 1e6;
                        if (finishStatus != noErr && decStatus == noErr) decStatus = finishStatus;
                    }
                }
                OSStatus werr = VTDecompressionSessionWaitForAsynchronousFrames(dec);
                uint64_t decT1 = monotonic_ns();
                if (werr != noErr && decStatus == noErr) decStatus = werr;
                BOOL postDecOK = NO;
                BOOL postDecHw = read_session_bool_prop(
                    dec, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, &postDecOK);
                if (postDecOK) { decHwPropOK = YES; decHwUsed = postDecHw; }
                VTDecompressionSessionInvalidate(dec);
                CFRelease(dec);
                decodedFrames = atomic_load_explicit(&decCol->decodedFrames, memory_order_relaxed);
                decErrors = atomic_load_explicit(&decCol->errors, memory_order_relaxed);
                x420Frames = atomic_load_explicit(&decCol->x420Frames, memory_order_relaxed);
                fractionalFrames = atomic_load_explicit(&decCol->fractionalFrames, memory_order_relaxed);
                matchingFrames = atomic_load_explicit(&decCol->matchingFrames, memory_order_relaxed);
                sampledLuma = atomic_load_explicit(&decCol->sampledLuma, memory_order_relaxed);
                lumaError = atomic_load_explicit(&decCol->lumaError, memory_order_relaxed);
                sampledPairs = atomic_load_explicit(&decCol->sampledPairs, memory_order_relaxed);
                matchingChroma = atomic_load_explicit(&decCol->matchingChroma, memory_order_relaxed);
                lowCbFrames = atomic_load_explicit(&decCol->lowCbFrames, memory_order_relaxed);
                lowCrFrames = atomic_load_explicit(&decCol->lowCrFrames, memory_order_relaxed);
                cbError = atomic_load_explicit(&decCol->cbError, memory_order_relaxed);
                crError = atomic_load_explicit(&decCol->crError, memory_order_relaxed);
                decSec = (double)(decT1 - decT0) / 1e9;
                decFps = decSec > 0.0 ? (double)decodedFrames / decSec : 0.0;
                decOK = (decStatus == noErr && decErrors == 0 && decodedFrames == frames);
            } else if (dec) {
                CFRelease(dec);
            }
        }
    }

    const BOOL hwEncOK = !cfg->require_hw || (encHwPropOK && encHwUsed);
    const BOOL samplesOK = !cfg->verify_x420 ||
        (decHwPropOK && decHwUsed && x420Frames == frames && fractionalFrames > 0 && matchingFrames == frames &&
         matchingChroma == frames && lowCbFrames > 0 && lowCrFrames > 0);
    BOOL ok = encOK && hwEncOK && hvcc10OK && (cfg->hevc_encode_only || (decOK && samplesOK));
    if (singleKey && ok && cfg->hevc_encode_only && encCol.packets.count == 1 &&
        encCol.keyframeCount == 1 && encCol.packets.firstObject.isKeyframe)
        *singleKey = encCol.packets.firstObject;
    if (outOK) *outOK = ok;
    return @{
        @"mode": cfg->hevc_encode_only ? @"main10-encode-only" : @"hevc-10bit-enc",
        @"decode_skipped": @(!!cfg->hevc_encode_only),
        @"verified_x420_frames": @(x420Frames),
        @"frames_with_low_luma_bits": @(fractionalFrames),
        @"matching_luma_frames": @(matchingFrames),
        @"sampled_luma_values": @(sampledLuma),
        @"mean_absolute_luma_error": @(sampledLuma ? (double)lumaError / (double)sampledLuma : 0.0),
        @"matching_chroma_frames": @(matchingChroma),
        @"sampled_chroma_pairs": @(sampledPairs),
        @"frames_with_low_cb_bits": @(lowCbFrames),
        @"frames_with_low_cr_bits": @(lowCrFrames),
        @"mean_absolute_cb_error": @(sampledPairs ? (double)cbError / (double)sampledPairs : 0.0),
        @"mean_absolute_cr_error": @(sampledPairs ? (double)crError / (double)sampledPairs : 0.0),
        @"async_finish": @(!!cfg->async_finish),
        @"finish_status": @(finishStatus),
        @"finish_ms": @(finishMs),
        @"ok": @(ok),
        @"width": @(width),
        @"height": @(height),
        @"frames_requested": @(frames),
        @"fps": @(fps),
        @"gop": @(gop),
        @"bitrate_mbps": @(bitrateMbps),
        @"profile_set_status": @(profSt),
        @"prepare_status": @(prepSt),
        @"pixel_format": @"x420",
        @"encode_ok": @(encOK),
        @"hw_encoder_used": @(encHwUsed),
        @"hw_encoder_prop_ok": @(encHwPropOK),
        @"encoder_id": encID,
        @"encode_status": @(encodeStatus),
        @"encoded_frames": @(encCol.packets.count),
        @"dropped_frames": @(encCol.droppedFrames),
        @"encode_errors": @(encCol.errors),
        @"keyframe_count": @(encCol.keyframeCount),
        @"max_keyframe_bytes": @(encCol.maxKeyframeBytes),
        @"total_encoded_bytes": @(encCol.totalBytes),
        @"encode_seconds": @(encSec),
        @"encode_fps": @(encFps),
        @"hvcc_profile_idc": @(hvccProfileIdc),
        @"hvcc_bit_depth_luma": @(hvccBitDepthLuma),
        @"hvcc_bit_depth_chroma": @(hvccBitDepthChroma),
        @"decode_ok": @(decOK),
        @"hw_decoder_used": @(decHwUsed),
        @"hw_decoder_prop_ok": @(decHwPropOK),
        @"decode_status": @(decStatus),
        @"decoded_frames": @(decodedFrames),
        @"decode_errors": @(decErrors),
        @"decode_seconds": @(decSec),
        @"decode_fps": @(decFps)
    };
}

// Fixed, opt-in VT lifetime test. Keep both callback contexts and the one
// compressed source alive through invalidation, including partial failures.
static int idle_handoff_smoke(void) {
    const vt_config_t cfg = {.width=3840, .height=2160, .frames=1, .fps=30, .gop=1,
        .bitrate_mbps=25, .require_hw=1, .hevc_10bit_enc=1, .hevc_encode_only=1};
    NSDictionary *before = query_vtpv_counters();
    BOOL encoded = NO;
    EncodedPacket *key = nil;
    NSDictionary *enc = run_hevc_10bit_enc_roundtrip(&cfg, &encoded, &key);
    __attribute__((objc_precise_lifetime)) NSMutableArray *keepers = [NSMutableArray array];
    if (key) [keepers addObject:key];
    NSMutableArray *results = [NSMutableArray array];
    VTDecompressionSessionRef dec[2] = {NULL, NULL};
    const NSDictionary *spec = @{(id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder:@YES};
    const NSDictionary *attrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey:@(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
        (id)kCVPixelBufferBytesPerRowAlignmentKey:@256, (id)kCVPixelBufferPlaneAlignmentKey:@4096,
        (id)kCVPixelBufferExtendedPixelsBottomKey:@16, (id)kCVPixelBufferIOSurfacePropertiesKey:@{}};
    uint64_t firstDone = 0, gap = 0;
    NSInteger total = 0;
    BOOL delivered = encoded && key && key.byteSize && CMSampleBufferGetNumSamples(key.sampleBuffer) == 1;
    for (unsigned i = 0; delivered && i < 2; ++i) {
        if (i) {
            do {
                const uint64_t elapsed = monotonic_ns() - firstDone;
                if (elapsed >= 700000000ull) break;
                usleep((useconds_t)((700000000ull - elapsed + 999ull) / 1000ull));
            } while (1);
            gap = monotonic_ns() - firstDone;
        }
        DecodeCollector *col = [DecodeCollector new];
        [keepers addObject:col];
        col->checkX420 = YES;
        col->expectedWidth = cfg.width;
        col->expectedHeight = cfg.height;
        VTDecompressionOutputCallbackRecord cb = {decode_output_cb, (__bridge void *)col};
        OSStatus rc = VTDecompressionSessionCreate(kCFAllocatorDefault,
            CMSampleBufferGetFormatDescription(key.sampleBuffer), (__bridge CFDictionaryRef)spec,
            (__bridge CFDictionaryRef)attrs, &cb, &dec[i]);
        VTDecodeInfoFlags flags = 0;
        if (!rc && dec[i]) {
            rc = VTDecompressionSessionDecodeFrame(dec[i], key.sampleBuffer, 0, (void *)(uintptr_t)1, &flags);
            if (!rc) rc = VTDecompressionSessionWaitForAsynchronousFrames(dec[i]);
        }
        BOOL prop = NO;
        BOOL hw = dec[i] && read_session_bool_prop(dec[i],
            kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, &prop);
        const NSInteger n = atomic_load(&col->decodedFrames), errors = atomic_load(&col->errors);
        const BOOL pixels = atomic_load(&col->x420Frames) == 1 && atomic_load(&col->matchingFrames) == 1 &&
                            atomic_load(&col->matchingChroma) == 1;
        delivered = !rc && !(flags & kVTDecodeInfo_FrameDropped) && prop && hw && n == 1 && !errors && pixels;
        total += n;
        [results addObject:@{@"status":@(rc), @"decoded_frames":@(n), @"errors":@(errors),
            @"hw_property_ok":@(prop), @"hw_used":@(hw), @"matching_x420":@(pixels), @"ok":@(delivered)}];
        if (!i && delivered) firstDone = monotonic_ns();
    }
    const BOOL distinct = dec[0] && dec[1] && dec[0] != dec[1];
    for (unsigned i = 0; i < 2; ++i) if (dec[i]) {
        VTDecompressionSessionInvalidate(dec[i]);
        CFRelease(dec[i]);
    }
    NSDictionary *after = query_vtpv_counters();
    NSDictionary *delta = compute_vtpv_delta(before, after);
    BOOL counters = YES;
    for (NSString *suffix in @[@"dec-sessions",@"dec-frames-in",@"dec-frames",@"enc-frames",@"errors",@"dropped",@"refused"]) {
        NSString *name = [@"piano-video-vt-" stringByAppendingString:suffix];
        counters &= [before[name] isKindOfClass:NSNumber.class] && [after[name] isKindOfClass:NSNumber.class];
    }
    const BOOL countsOK = counters && [delta[@"dec_sessions_delta"] longLongValue] == 2 &&
        [delta[@"dec_frames_in_delta"] longLongValue] == 2 && [delta[@"dec_frames_delta"] longLongValue] == 2 &&
        [delta[@"enc_frames_delta"] longLongValue] == 1 && ![delta[@"errors_delta"] longLongValue] &&
        ![delta[@"dropped_delta"] longLongValue] && ![delta[@"refused_delta"] longLongValue];
    delivered = delivered && distinct && results.count == 2 && total == 2 && gap >= 650000000ull;
    const BOOL ok = delivered && countsOK;
    NSDictionary *out = @{@"mode":@"idle-handoff-smoke", @"encoder":enc, @"decoders":results,
        @"decoded_frames":@(total), @"distinct_sessions":@(distinct), @"idle_ms":@((double)gap / 1e6),
        @"delivery_ok":@(delivered), @"counters_available":@(counters), @"counters_ok":@(countsOK),
        @"vtpv_delta":delta, @"eviction_status":@"requires-driver-log", @"all_ok":@(ok)};
    NSData *data = [NSJSONSerialization dataWithJSONObject:out options:NSJSONWritingSortedKeys error:NULL];
    if (!data) return 2;
    fwrite(data.bytes, 1, data.length, stdout);
    putchar('\n');
    return ok ? 0 : 1;
}

static NSDictionary *codec_stats_to_dict(CodecStats *s) {
    return @{
        @"codec": s.name ?: @"",
        @"encode_ok": @(s.encodeOK),
        @"hw_encoder_used": @(s.hwEncoderUsed),
        @"hw_encoder_prop_ok": @(s.hwEncoderPropOK),
        @"encoder_id": s.encoderID ?: @"",
        @"matched_encoders": s.matchedEncoders ?: @[],
        @"encoder_props": s.encoderProps ?: @{},
        @"encode_status": @(s.encodeStatus),
        @"encoded_frames": @(s.encodedFrames),
        @"dropped_frames": @(s.droppedFrames),
        @"encode_errors": @(s.encodeErrors),
        @"keyframe_count": @(s.keyframeCount),
        @"max_keyframe_bytes": @(s.maxKeyframeBytes),
        @"total_encoded_bytes": @(s.totalEncodedBytes),
        @"encode_seconds": @(s.encodeSeconds),
        @"encode_fps": @(s.encodeFps),
        @"decode_ok": @(s.decodeOK),
        @"hw_decoder_used": @(s.hwDecoderUsed),
        @"hw_decoder_prop_ok": @(s.hwDecoderPropOK),
        @"decode_status": @(s.decodeStatus),
        @"decoded_frames": @(s.decodedFrames),
        @"decode_errors": @(s.decodeErrors),
        @"decode_seconds": @(s.decodeSeconds),
        @"decode_fps": @(s.decodeFps)
    };
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 3 && !strcmp(argv[0],"--video") && !strcmp(argv[1],"--idle-handoff-smoke") &&
            !strcmp(argv[2],"--json")) return idle_handoff_smoke();
        for (int i = 1; i < argc; ++i)
            if (!strcmp(argv[i], "--idle-handoff-smoke")) return 2;
        if (argc == 2 && !strcmp(argv[1], "--watch-lifecycle")) return watch_lifecycle();
        vt_config_t cfg;
        int parse_rc = parse_args(argc, argv, &cfg);
        if (parse_rc != 0) {
            return parse_rc == 1 ? 0 : parse_rc;
        }

        NSDictionary *vtpvBefore = query_vtpv_counters();
        NSDictionary *pvBefore = query_pianovideo_counters();
        NSMutableArray<CodecStats *> *results = [NSMutableArray array];
        BOOL allOK = YES;

        if (cfg.decode_8k) {
            NSDictionary *vtpvMid = nil;
            BOOL ok8k = NO;
            int gopMax = (cfg.gop > 0 && cfg.gop <= 30) ? cfg.gop : 12;
            int warmup = cfg.warmup_override >= 0 ? cfg.warmup_override : (cfg.frames_8k >= 17 ? 15 : 0);
            int maxInflight = cfg.inflight > 0 ? cfg.inflight : 4;
            NSDictionary *res = run_decode_ceiling_params(&cfg, 7680, 4320, 30,
                                                          cfg.frames_8k, warmup, maxInflight, 0, gopMax,
                                                          vtpvBefore, &vtpvMid, &ok8k);
            NSDictionary *vtpvAfter = query_vtpv_counters();
            NSDictionary *pvAfter = query_pianovideo_counters();
            NSDictionary *vtpvDelta = compute_vtpv_delta(vtpvBefore, vtpvAfter);
            NSDictionary *report = @{
                @"tool": @"video-vt-bench",
                @"mode": @"8k-decode",
                @"all_ok": @(ok8k),
                @"decode_8k": res,
                @"vtpv_delta": vtpvDelta,
                @"vtpv_before": vtpvBefore,
                @"vtpv_mid": vtpvMid ?: @{},
                @"vtpv_after": vtpvAfter,
                @"pianovideo_before": pvBefore,
                @"pianovideo_after": pvAfter
            };
            NSData *jdata = [NSJSONSerialization dataWithJSONObject:report
                                                          options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys
                                                            error:nil];
            NSString *jstr = jdata ? [[NSString alloc] initWithData:jdata encoding:NSUTF8StringEncoding] : @"{}";
            if (cfg.json_only) {
                printf("%s\n", jstr.UTF8String);
            } else {
                printf("[8k-decode] mode=%s ok=%s hw=%s inflight=%d frames=%d warmup=%d measured=%d fps=%.2f "
                       "frame_ms(p50=%.2f p95=%.2f max=%.2f) lat_ms(p50=%.2f p95=%.2f max=%.2f) "
                       "zc=%lld/%lld opp_mhz=%s dropped=%d errors=%d err(st=%d sync=%d cb=%d)\n",
                       [res[@"mode"] ?: @"?" description].UTF8String,
                       ok8k ? "yes" : "no",
                       [res[@"hw_decoder_prop_ok"] boolValue]
                           ? ([res[@"hw_decoder_used"] boolValue] ? "yes" : "no") : "?",
                       [res[@"ceiling_inflight"] intValue],
                       [res[@"frames_requested"] intValue],
                       [res[@"warmup_frames"] intValue],
                       [res[@"measured_frames"] intValue],
                       [res[@"steady_fps"] doubleValue],
                       [res[@"frame_p50_ms"] doubleValue],
                       [res[@"frame_p95_ms"] doubleValue],
                       [res[@"frame_max_ms"] doubleValue],
                       [res[@"latency_p50_ms"] doubleValue],
                       [res[@"latency_p95_ms"] doubleValue],
                       [res[@"latency_max_ms"] doubleValue],
                       [res[@"zc_hits_delta"] longLongValue],
                       [res[@"zc_misses_delta"] longLongValue],
                       [res[@"opp_mhz"] ?: @"n/a" description].UTF8String,
                       [res[@"dropped_frames"] intValue],
                       [res[@"decode_errors"] intValue],
                       [res[@"decode_status"] intValue],
                       [res[@"first_sync_error"] intValue],
                       [res[@"first_cb_error"] intValue]);
                printf("--- JSON ---\n%s\n", jstr.UTF8String);
            }
            return ok8k ? 0 : 1;
        }

        if (cfg.vp9_4k || cfg.av1_4k) {
            NSMutableArray<NSDictionary *> *codecRuns = [NSMutableArray array];
            BOOL multiOK = YES;
            if (cfg.vp9_4k) {
                NSDictionary *before = query_vtpv_counters();
                BOOL ok = NO;
                NSDictionary *r = run_ivf_decode_bench(@"vp9-4k", kCMVideoCodecType_VP9, "vpcC",
                                                       kEmbeddedVp9_4K_IvfB64, cfg.vp9_ivf, &cfg, before, &ok);
                [codecRuns addObject:r];
                if (!ok) multiOK = NO;
            }
            if (cfg.av1_4k) {
                NSDictionary *before = query_vtpv_counters();
                BOOL ok = NO;
                NSDictionary *r = run_ivf_decode_bench(@"av1-4k", kCMVideoCodecType_AV1, "av1C",
                                                       kEmbeddedAv1_4K_IvfB64, cfg.av1_ivf, &cfg, before, &ok);
                [codecRuns addObject:r];
                if (!ok) multiOK = NO;
            }
            NSDictionary *vtpvAfter = query_vtpv_counters();
            NSDictionary *pvAfter = query_pianovideo_counters();
            NSDictionary *vtpvDelta = compute_vtpv_delta(vtpvBefore, vtpvAfter);
            NSDictionary *report = @{
                @"tool": @"video-vt-bench",
                @"mode": cfg.ivf_samples ? @"ivf-samples" : @"vp9-av1-4k",
                @"all_ok": @(multiOK),
                @"runs": codecRuns,
                @"vtpv_delta": vtpvDelta,
                @"vtpv_before": vtpvBefore,
                @"vtpv_after": vtpvAfter,
                @"pianovideo_before": pvBefore,
                @"pianovideo_after": pvAfter
            };
            NSData *jdata = [NSJSONSerialization dataWithJSONObject:report
                                                          options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys
                                                            error:nil];
            NSString *jstr = jdata ? [[NSString alloc] initWithData:jdata encoding:NSUTF8StringEncoding] : @"{}";
            if (cfg.json_only) {
                printf("%s\n", jstr.UTF8String);
            } else {
                for (NSDictionary *r in codecRuns) {
                    printf("[%s] ok=%s hw=%s %dx%d inflight=%d frames=%d/%d fps=%.2f "
                           "frame_ms(p50=%.2f p95=%.2f max=%.2f) zc=%lld/%lld opp_mhz=%s "
                           "dropped=%d errors=%d err(st=%d sync=%d cb=%d) stream=[%s]\n",
                           [r[@"mode"] ?: @"?" description].UTF8String,
                           [r[@"ok"] boolValue] ? "yes" : "no",
                           [r[@"hw_decoder_prop_ok"] boolValue]
                               ? ([r[@"hw_decoder_used"] boolValue] ? "yes" : "no") : "?",
                           [r[@"width"] intValue], [r[@"height"] intValue],
                           [r[@"inflight"] intValue],
                           [r[@"decoded_frames"] intValue], [r[@"frames_requested"] intValue],
                           [r[@"steady_fps"] doubleValue],
                           [r[@"frame_p50_ms"] doubleValue],
                           [r[@"frame_p95_ms"] doubleValue],
                           [r[@"frame_max_ms"] doubleValue],
                           [r[@"zc_hits_delta"] longLongValue],
                           [r[@"zc_misses_delta"] longLongValue],
                           [r[@"opp_mhz"] ?: @"n/a" description].UTF8String,
                           [r[@"dropped_frames"] intValue],
                           [r[@"decode_errors"] intValue],
                           [r[@"decode_status"] intValue],
                           [r[@"first_sync_error"] intValue],
                           [r[@"first_cb_error"] intValue],
                           [r[@"stream_complexity"] ?: @"?" description].UTF8String);
                }
                printf("--- JSON ---\n%s\n", jstr.UTF8String);
            }
            return multiOK ? 0 : 1;
        }

        if (cfg.hevc_10bit_enc) {
            BOOL ok10 = NO;
            NSDictionary *r = run_hevc_10bit_enc_roundtrip(&cfg, &ok10, NULL);
            NSDictionary *vtpvAfter = query_vtpv_counters();
            NSDictionary *pvAfter = query_pianovideo_counters();
            NSDictionary *vtpvDelta = compute_vtpv_delta(vtpvBefore, vtpvAfter);
            NSDictionary *report = @{
                @"tool": @"video-vt-bench",
                @"mode": cfg.hevc_encode_only ? @"main10-encode-only" : @"hevc-10bit-enc",
                @"all_ok": @(ok10),
                @"hevc_10bit": r,
                @"vtpv_delta": vtpvDelta,
                @"vtpv_before": vtpvBefore,
                @"vtpv_after": vtpvAfter,
                @"pianovideo_before": pvBefore,
                @"pianovideo_after": pvAfter
            };
            NSData *jdata = [NSJSONSerialization dataWithJSONObject:report
                                                          options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys
                                                            error:nil];
            NSString *jstr = jdata ? [[NSString alloc] initWithData:jdata encoding:NSUTF8StringEncoding] : @"{}";
            if (cfg.json_only) {
                printf("%s\n", jstr.UTF8String);
            } else {
                printf("[hevc-10bit-enc] ok=%s %dx%d x420 enc=%s(hw=%s,id=%s,err=%d,frames=%d,drop=%d,kf=%d,max_kf=%zuB,%.2ffps) "
                       "hvcC(prof=%d,bit=%d/%d) dec=%s(hw=%s,err=%d,frames=%d,%.2ffps)\n",
                       ok10 ? "yes" : "no",
                       [r[@"width"] intValue], [r[@"height"] intValue],
                       [r[@"encode_ok"] boolValue] ? "OK" : "FAIL",
                       [r[@"hw_encoder_prop_ok"] boolValue] ? ([r[@"hw_encoder_used"] boolValue] ? "yes" : "no") : "?",
                       [r[@"encoder_id"] ?: @"?" description].UTF8String,
                       [r[@"encode_status"] intValue],
                       [r[@"encoded_frames"] intValue],
                       [r[@"dropped_frames"] intValue],
                       [r[@"keyframe_count"] intValue],
                       (size_t)[r[@"max_keyframe_bytes"] unsignedLongLongValue],
                       [r[@"encode_fps"] doubleValue],
                       [r[@"hvcc_profile_idc"] intValue],
                       [r[@"hvcc_bit_depth_luma"] intValue],
                       [r[@"hvcc_bit_depth_chroma"] intValue],
                       cfg.hevc_encode_only ? "SKIP" : ([r[@"decode_ok"] boolValue] ? "OK" : "FAIL"),
                       [r[@"hw_decoder_prop_ok"] boolValue] ? ([r[@"hw_decoder_used"] boolValue] ? "yes" : "no") : "?",
                       [r[@"decode_status"] intValue],
                       [r[@"decoded_frames"] intValue],
                       [r[@"decode_fps"] doubleValue]);
                printf("--- JSON ---\n%s\n", jstr.UTF8String);
            }
            return ok10 ? 0 : 1;
        }

        if (cfg.decode_ceiling) {
            NSDictionary *vtpvMid = nil;
            BOOL ceilOK = NO;
            NSDictionary *ceil = run_decode_ceiling(&cfg, vtpvBefore, &vtpvMid, &ceilOK);
            NSDictionary *vtpvAfter = query_vtpv_counters();
            NSDictionary *pvAfter = query_pianovideo_counters();
            NSDictionary *vtpvDelta = compute_vtpv_delta(vtpvBefore, vtpvAfter);
            NSDictionary *report = @{
                @"tool": @"video-vt-bench",
                @"mode": @"decode-ceiling",
                @"all_ok": @(ceilOK),
                @"ceiling": ceil,
                @"vtpv_delta": vtpvDelta,
                @"vtpv_before": vtpvBefore,
                @"vtpv_mid": vtpvMid ?: @{},
                @"vtpv_after": vtpvAfter,
                @"pianovideo_before": pvBefore,
                @"pianovideo_after": pvAfter
            };
            NSError *jerr = nil;
            NSData *jdata = [NSJSONSerialization dataWithJSONObject:report
                                                          options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys
                                                            error:&jerr];
            NSString *jstr = jdata ? [[NSString alloc] initWithData:jdata encoding:NSUTF8StringEncoding] : @"{}";
            if (cfg.json_only) {
                printf("%s\n", jstr.UTF8String);
            } else {
                NSString *oppStr = ceil[@"opp_mhz"] ? [ceil[@"opp_mhz"] description] : @"n/a";
                NSString *ackStr = ceil[@"avg_ack_us"] ? [ceil[@"avg_ack_us"] description] : @"n/a";
                NSString *pfStr = ceil[@"prefetch_depth"] ? [ceil[@"prefetch_depth"] description] : @"n/a";
                printf("[ceiling] mode=%s ok=%s hw=%s inflight=%d frames=%d warmup=%d measured=%d fps=%.2f "
                       "frame_ms(p50=%.2f p95=%.2f max=%.2f) lat_ms(p50=%.2f p95=%.2f max=%.2f) "
                       "zc=%lld/%lld opp_mhz=%s avg_ack_us=%s prefetch=%s dropped=%d errors=%d "
                       "err(st=%d sync=%d cb=%d) "
                       "surf(ios=%s fmt=%s planes=%lu p0_stride=%lu p0_mod4k=%lu uv_off=%lu)\n",
                       [ceil[@"mode"] ?: @"?" description].UTF8String,
                       ceilOK ? "yes" : "no",
                       [ceil[@"hw_decoder_prop_ok"] boolValue]
                           ? ([ceil[@"hw_decoder_used"] boolValue] ? "yes" : "no") : "?",
                       [ceil[@"ceiling_inflight"] intValue],
                       [ceil[@"frames_requested"] intValue],
                       [ceil[@"warmup_frames"] intValue],
                       [ceil[@"measured_frames"] intValue],
                       [ceil[@"steady_fps"] doubleValue],
                       [ceil[@"frame_p50_ms"] doubleValue],
                       [ceil[@"frame_p95_ms"] doubleValue],
                       [ceil[@"frame_max_ms"] doubleValue],
                       [ceil[@"latency_p50_ms"] doubleValue],
                       [ceil[@"latency_p95_ms"] doubleValue],
                       [ceil[@"latency_max_ms"] doubleValue],
                       [ceil[@"zc_hits_delta"] longLongValue],
                       [ceil[@"zc_misses_delta"] longLongValue],
                       oppStr.UTF8String,
                       ackStr.UTF8String,
                       pfStr.UTF8String,
                       [ceil[@"dropped_frames"] intValue],
                       [ceil[@"decode_errors"] intValue],
                       [ceil[@"decode_status"] intValue],
                       [ceil[@"first_sync_error"] intValue],
                       [ceil[@"first_cb_error"] intValue],
                       [ceil[@"surface_is_iosurface"] boolValue] ? "yes" : "no",
                       [ceil[@"surface_format"] ?: @"?" description].UTF8String,
                       (unsigned long)[ceil[@"surface_planes"] unsignedLongValue],
                       (unsigned long)[ceil[@"surface_p0_stride"] unsignedLongValue],
                       (unsigned long)[ceil[@"surface_p0_align_mod_4k"] unsignedLongValue],
                       (unsigned long)[ceil[@"surface_uv_offset"] unsignedLongValue]);
                printf("[vtpv_mid] opp_mhz=%s zc_hits=%s zc_misses=%s avg_ack_us=%s prefetch_depth=%s refused=%s\n",
                       [vtpvMid[@"piano-video-vt-opp-mhz"] ?: @"n/a" description].UTF8String,
                       [vtpvMid[@"piano-video-vt-zc-hits"] ?: @"n/a" description].UTF8String,
                       [vtpvMid[@"piano-video-vt-zc-misses"] ?: @"n/a" description].UTF8String,
                       [vtpvMid[@"piano-video-vt-avg-ack-us"] ?: @"n/a" description].UTF8String,
                       [vtpvMid[@"piano-video-vt-prefetch-depth"] ?: @"n/a" description].UTF8String,
                       [vtpvMid[@"piano-video-vt-refused"] ?: @"n/a" description].UTF8String);
                printf("[vtpv_delta] dec_frames_delta=%lld dec_frames_in_delta=%lld dec_sessions_delta=%lld "
                       "refused_delta=%lld zc_hits_delta=%lld zc_misses_delta=%lld\n",
                       [vtpvDelta[@"dec_frames_delta"] longLongValue],
                       [vtpvDelta[@"dec_frames_in_delta"] longLongValue],
                       [vtpvDelta[@"dec_sessions_delta"] longLongValue],
                       [vtpvDelta[@"refused_delta"] longLongValue],
                       [vtpvDelta[@"zc_hits_delta"] longLongValue],
                       [vtpvDelta[@"zc_misses_delta"] longLongValue]);
                printf("[vtpv_after] opp_mhz=%s zc_hits=%s zc_misses=%s avg_ack_us=%s prefetch_depth=%s refused=%s\n",
                       [vtpvAfter[@"piano-video-vt-opp-mhz"] ?: @"n/a" description].UTF8String,
                       [vtpvAfter[@"piano-video-vt-zc-hits"] ?: @"n/a" description].UTF8String,
                       [vtpvAfter[@"piano-video-vt-zc-misses"] ?: @"n/a" description].UTF8String,
                       [vtpvAfter[@"piano-video-vt-avg-ack-us"] ?: @"n/a" description].UTF8String,
                       [vtpvAfter[@"piano-video-vt-prefetch-depth"] ?: @"n/a" description].UTF8String,
                       [vtpvAfter[@"piano-video-vt-refused"] ?: @"n/a" description].UTF8String);
                printf("--- JSON ---\n%s\n", jstr.UTF8String);
            }
            return ceilOK ? 0 : 1;
        }

        if (cfg.do_h264) {
            CodecStats *s = run_codec_roundtrip(@"h264", kCMVideoCodecType_H264, &cfg);
            [results addObject:s];
            if (!s.encodeOK || !s.decodeOK) allOK = NO;
        }
        if (cfg.do_hevc) {
            CodecStats *s = run_codec_roundtrip(@"hevc", kCMVideoCodecType_HEVC, &cfg);
            [results addObject:s];
            if (!s.encodeOK || !s.decodeOK) allOK = NO;
        }

        NSMutableDictionary *extraDecoders = [NSMutableDictionary dictionary];
        if (!cfg.skip_vp9) {
            /* Register supplemental VP9/AV1 decoders per-process so macOS exposes HW decoders instead of -12906. */
            VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_VP9);
            VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_AV1);
            /* Minimal valid MP4 vpcC FullBox (Profile 0, Level 5.0, 8-bit 4:2:0) and av1C (Main, Level 5.0, 8-bit 4:2:0). */
            static const uint8_t kVpcc[12] = {
                0x01, 0x00, 0x00, 0x00,
                0x00, 0x32, 0x80,
                0x01, 0x01, 0x01, 0x00, 0x00
            };
            static const uint8_t kAv1c[4] = {
                0x81, 0x0C, 0x0C, 0x00
            };
            int probeW = cfg.width > 4096 ? 3840 : cfg.width;
            int probeH = cfg.height > 2176 ? 2160 : cfg.height;
            NSDictionary *vp9Probe = probe_hw_decoder(@"vp9", kCMVideoCodecType_VP9, "vpcC",
                                                      kVpcc, sizeof(kVpcc), probeW, probeH, cfg.no_hw_spec);
            NSDictionary *av1Probe = probe_hw_decoder(@"av1", kCMVideoCodecType_AV1, "av1C",
                                                      kAv1c, sizeof(kAv1c), probeW, probeH, cfg.no_hw_spec);
            extraDecoders[@"supplemental_registered"] = @YES;
            extraDecoders[@"vp9_hw_decode"] = vp9Probe[@"hw_decode_supported"];
            extraDecoders[@"av1_hw_decode"] = av1Probe[@"hw_decode_supported"];
            extraDecoders[@"vp9_probe"] = vp9Probe;
            extraDecoders[@"av1_probe"] = av1Probe;
        }

        NSDictionary *vtpvAfter = query_vtpv_counters();
        NSDictionary *pvAfter = query_pianovideo_counters();
        NSDictionary *vtpvDelta = compute_vtpv_delta(vtpvBefore, vtpvAfter);

        NSMutableArray *jsonResults = [NSMutableArray array];
        for (CodecStats *s in results) {
            [jsonResults addObject:codec_stats_to_dict(s)];
        }
        NSDictionary *report = @{
            @"tool": @"video-vt-bench",
            @"width": @(cfg.width),
            @"height": @(cfg.height),
            @"frames_requested": @(cfg.frames),
            @"fps": @(cfg.fps),
            @"gop": @(cfg.gop),
            @"bitrate_mbps": @(cfg.bitrate_mbps),
            @"hw_spec_requested": @(!cfg.no_hw_spec),
            @"require_hw_requested": @(cfg.require_hw != 0),
            @"encoder_id_requested": cfg.encoder_id ? [NSString stringWithUTF8String:cfg.encoder_id] : @"",
            @"all_ok": @(allOK),
            @"codecs": jsonResults,
            @"extra_decoders": extraDecoders,
            @"vtpv_messages_delta": vtpvDelta[@"messages_delta"],
            @"vtpv_delta": vtpvDelta,
            @"vtpv_before": vtpvBefore,
            @"vtpv_after": vtpvAfter,
            @"pianovideo_before": pvBefore,
            @"pianovideo_after": pvAfter
        };

        NSError *jerr = nil;
        NSData *jdata = [NSJSONSerialization dataWithJSONObject:report
                                                      options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys
                                                        error:&jerr];
        NSString *jstr = jdata ? [[NSString alloc] initWithData:jdata encoding:NSUTF8StringEncoding] : @"{}";

        if (cfg.json_only) {
            printf("%s\n", jstr.UTF8String);
        } else {
            printf("=== video-vt-bench (%dx%d, frames=%d, gop=%d, %d Mbps, hw_spec=%s) ===\n",
                   cfg.width, cfg.height, cfg.frames, cfg.gop, cfg.bitrate_mbps,
                   cfg.no_hw_spec ? "no" : "yes");
            for (CodecStats *s in results) {
                printf("[%s] enc=%s(hw=%s,id=%s,err=%d,frames=%ld,drop=%ld,kf=%ld,max_kf=%zuB,%.2ffps) "
                       "dec=%s(hw=%s,err=%d,frames=%ld,%.2ffps)\n",
                       s.name.UTF8String,
                       s.encodeOK ? "OK" : "FAIL",
                       s.hwEncoderPropOK ? (s.hwEncoderUsed ? "yes" : "no") : "?",
                       (s.encoderID.length ? s.encoderID.UTF8String : "?"),
                       (int)s.encodeStatus,
                       (long)s.encodedFrames, (long)s.droppedFrames,
                       (long)s.keyframeCount, s.maxKeyframeBytes, s.encodeFps,
                       s.decodeOK ? "OK" : "FAIL",
                       s.hwDecoderPropOK ? (s.hwDecoderUsed ? "yes" : "no") : "?",
                       (int)s.decodeStatus,
                       (long)s.decodedFrames, s.decodeFps);
                for (NSDictionary *me in s.matchedEncoders) {
                    printf("  encoder_list: id=%s hw=%s name=%s rating=%s\n",
                           [me[@"EncoderID"] ?: @"?" description].UTF8String,
                           [me[@"IsHardwareAccelerated"] ?: @"?" description].UTF8String,
                           [me[@"EncoderName"] ?: me[@"DisplayName"] ?: @"?" description].UTF8String,
                           [me[@"VTRating"] ?: @"?" description].UTF8String);
                }
            }
            if (!cfg.skip_vp9) {
                NSDictionary *vp9P = extraDecoders[@"vp9_probe"];
                NSDictionary *av1P = extraDecoders[@"av1_probe"];
                printf("hw_decode_support: vp9=%s(sess=%s,st=%d,hw=%s) av1=%s(sess=%s,st=%d,hw=%s)\n",
                       [vp9P[@"hw_decode_supported"] boolValue] ? "yes" : "no",
                       [vp9P[@"session_ok"] boolValue] ? "OK" : "FAIL",
                       [vp9P[@"session_status"] intValue],
                       [vp9P[@"hw_decoder_prop_ok"] boolValue] ? ([vp9P[@"hw_decoder_used"] boolValue] ? "yes" : "no") : "?",
                       [av1P[@"hw_decode_supported"] boolValue] ? "yes" : "no",
                       [av1P[@"session_ok"] boolValue] ? "OK" : "FAIL",
                       [av1P[@"session_status"] intValue],
                       [av1P[@"hw_decoder_prop_ok"] boolValue] ? ([av1P[@"hw_decoder_used"] boolValue] ? "yes" : "no") : "?");
            }
            printf("VTPV present: before=%s after=%s msgs=+%lld opens=+%lld dec=+%lld enc=+%lld vp9=+%lld av1=+%lld err=+%lld last_err=%d quar=%d\n",
                   [vtpvBefore[@"service_present"] boolValue] ? "yes" : "no",
                   [vtpvAfter[@"service_present"] boolValue] ? "yes" : "no",
                   [vtpvDelta[@"messages_delta"] longLongValue],
                   [vtpvDelta[@"opens_delta"] longLongValue],
                   [vtpvDelta[@"dec_frames_delta"] longLongValue],
                   [vtpvDelta[@"enc_frames_delta"] longLongValue],
                   [vtpvDelta[@"vp9_frames_delta"] longLongValue],
                   [vtpvDelta[@"av1_frames_delta"] longLongValue],
                   [vtpvDelta[@"errors_delta"] longLongValue],
                   [vtpvAfter[@"piano-video-vt-last-error"] intValue],
                   [vtpvAfter[@"piano-video-vt-quarantine"] intValue]);
            printf("PianoVideo present: before=%s after=%s\n",
                   [pvBefore[@"service_present"] boolValue] ? "yes" : "no",
                   [pvAfter[@"service_present"] boolValue] ? "yes" : "no");
            printf("--- JSON ---\n%s\n", jstr.UTF8String);
        }

        return allOK ? 0 : 1;
    }
}
