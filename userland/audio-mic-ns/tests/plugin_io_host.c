/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host tests for PianoMicNS.c IO callbacks with PIANO_MICNS_TEST_TAP enabled:
 *   - StartIO / StopIO / RemoveDeviceClient client refcounting and seed progression
 *   - GetZeroTimeStamp alignment to the 16384-frame grid
 *   - Negative, NaN, Inf, near-UINT64_MAX, and oversized ReadInput rejection
 *   - Dual-context ReadInput determinism under +100 ppm drift
 *   - Sample-time jump resynchronization and post-stop silence
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "MicNsCore.h"

static unsigned g_checks;
#define EXPECT(expr)                                                               \
    do {                                                                           \
        ++g_checks;                                                                \
        if (!(expr)) {                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);        \
            exit(1);                                                               \
        }                                                                          \
    } while (0)

static uint8_t g_tap_buf[PIANO_TAP_BYTES] __attribute__((aligned(16)));
const PianoTapHeader *piano_micns_test_tap;
int piano_micns_test_bypass = 1;
void *PianoMicNS_Create(CFAllocatorRef allocator, CFUUIDRef type);

static AudioServerPlugInDriverRef g_drv;
static PianoTapHeader *g_tap;
static uint64_t g_written;
static double g_frac;

static void push_frames(double frames)
{
    g_frac += frames;
    int16_t period[480];
    while (g_frac >= 480.0) {
        for (uint32_t i = 0u; i < 480u; ++i)
            period[i] = (int16_t)(g_written++ & 0x3fffu);
        audio_tap_write(g_tap, period, 480u, 32767u, 0, 0u);
        g_frac -= 480.0;
    }
}

static void read_as(UInt32 client, double sample_time, float *dst, UInt32 n)
{
    AudioServerPlugInIOCycleInfo info;
    memset(&info, 0, sizeof(info));
    info.mInputTime.mSampleTime = sample_time;
    info.mInputTime.mFlags = kAudioTimeStampSampleTimeValid;
    EXPECT((*g_drv)->DoIOOperation(g_drv, 2u, 3u, client, kAudioServerPlugInIOOperationReadInput,
                                   n, &info, dst, NULL) == 0);
}

static void read_cycle(double sample_time, float *dst, UInt32 n)
{
    read_as(1u, sample_time, dst, n);
}

static void test_cache_boundaries(double t)
{
    float a[480], b[480];
    for (unsigned action = 0; action < 6; ++action) {
        for (int i = 0; i < 16; ++i) {
            t += 480.0;
            push_frames(480.0);
            read_as(1u, t, a, 480u);
        }
        read_as(2u, t, b, 480u);
        EXPECT(!memcmp(a, b, sizeof(a)) && (a[0] != 0.0f || a[1] != 0.0f));
        switch (action) {
            case 0: audio_tap_control(g_tap, 32767u, 1); break;
            case 1: audio_tap_control(g_tap, 0, 0); break;
            case 2: // No client observed the muted interval.
                audio_tap_control(g_tap, 32767u, 1);
                audio_tap_control(g_tap, 32767u, 0);
                break;
            case 3:
                audio_tap_layout(g_tap, 2);
                audio_tap_layout(g_tap, 1);
                break;
            case 4: audio_tap_discard(g_tap); break;
            case 5: t += 50000.0; break;
        }
        // The other's cached block and even its preceding half-overlap
        // must both be silent. The original cache hit bypassed micns_read.
        read_as(2u, t, b, 480u);
        read_as(1u, t - 240.0, a, 480u);
        for (int i = 0; i < 480; ++i) EXPECT(a[i] == 0.0f && b[i] == 0.0f);
        audio_tap_control(g_tap, 32767u, 0);
    }
}

int main(void)
{
    g_tap = (PianoTapHeader *)(void *)g_tap_buf;
    audio_tap_init(g_tap);
    piano_micns_test_tap = g_tap;

    void *iface = PianoMicNS_Create(NULL, kAudioServerPlugInTypeUUID);
    EXPECT(iface != NULL);
    g_drv = iface;
    static const AudioServerPlugInHostInterface host = {0};
    EXPECT((*g_drv)->Initialize(g_drv, (AudioServerPlugInHostRef)&host) == 0);
    EXPECT((*g_drv)->StartIO(g_drv, 2u, 1u) == 0);

    Float64 st = -1.0;
    UInt64 ht = 0u, seed = 0u;
    EXPECT((*g_drv)->GetZeroTimeStamp(g_drv, 2u, 1u, &st, &ht, &seed) == 0);
    EXPECT(fmod(st, 16384.0) == 0.0 && ht > 0u && seed >= 1u);

    static float a[512], b[512], large[4096];
    const double bad_times[] = {-1024.0, NAN, INFINITY, -INFINITY, 0x1p64};
    for (size_t k = 0u; k < sizeof(bad_times) / sizeof(bad_times[0]); ++k) {
        a[0] = a[511] = 1.0f;
        read_cycle(bad_times[k], a, 512u);
        for (int i = 0; i < 512; ++i) EXPECT(a[i] == 0.0f);
    }
    large[0] = large[4095] = 1.0f;
    read_cycle(0x1.fffffffffffffp63, large, 4096u);
    EXPECT(large[0] == 0.0f && large[4095] == 0.0f);

    AudioServerPlugInIOCycleInfo info = {0};
    EXPECT((*g_drv)->DoIOOperation(g_drv, 2u, 3u, 1u, kAudioServerPlugInIOOperationReadInput,
                                   16385u, &info, a, NULL) == kAudioHardwareBadPropertySizeError);

    double t = 0.0;
    int prev = -1;
    uint64_t bad = 0u, slips = 0u, delivered = 0u, primed_cycle = 0u;
    for (uint64_t c = 0u; c < 6000u; ++c, t += 512.0) {
        push_frames(512.0 * 1.0001);
        read_cycle(t, a, 512u);
        read_cycle(t, b, 512u);
        EXPECT(memcmp(a, b, sizeof(a)) == 0);
        int nz = 0;
        for (int i = 0; i < 512; ++i) nz |= (a[i] != 0.0f);
        if (!nz && !primed_cycle) continue;
        if (!primed_cycle) primed_cycle = c;
        for (int i = 0; i < 512; ++i) {
            const int v = (int)lrintf(a[i] * 32768.0f);
            if (prev >= 0) {
                const int d = (v - prev) & 0x3fff;
                if (d == 0 || d == 2) slips++;
                else if (d != 1) bad++;
            }
            prev = v;
            delivered++;
        }
    }
    EXPECT(primed_cycle > 0u && primed_cycle < 20u && bad == 0u && delivered > 5900u * 512u);
    EXPECT(slips > 50u && slips < 400u);

    /* Sample-time jump clears old window and resumes cleanly. */
    t += 50000.0;
    push_frames(512.0);
    read_cycle(t, a, 512u);
    read_cycle(t - 512.0, b, 512u);
    for (int i = 0; i < 512; ++i) EXPECT(b[i] == 0.0f);

    t += 512.0;
    prev = -1;
    bad = 0u;
    int resumed = 0;
    for (int c = 0; c < 400; ++c, t += 512.0) {
        push_frames(512.0);
        read_cycle(t, a, 512u);
        int nz = 0;
        for (int i = 0; i < 512; ++i) nz |= (a[i] != 0.0f);
        if (!nz) continue;
        resumed++;
        for (int i = 0; i < 512; ++i) {
            const int v = (int)lrintf(a[i] * 32768.0f);
            if (prev >= 0) {
                const int d = (v - prev) & 0x3fff;
                if (d != 0 && d != 1 && d != 2) bad++;
            }
            prev = v;
        }
    }
    EXPECT(resumed > 350 && bad <= 1u);

    /* Client refcount + epoch seed behavior. */
    EXPECT((*g_drv)->StartIO(g_drv, 2u, 2u) == 0);
    EXPECT((*g_drv)->StartIO(g_drv, 2u, 2u) == 0);
    test_cache_boundaries(t);
    const AudioServerPlugInClientInfo c1 = {.mClientID = 1u};
    const AudioServerPlugInClientInfo c2 = {.mClientID = 2u};
    EXPECT((*g_drv)->RemoveDeviceClient(g_drv, 2u, &c1) == 0);
    EXPECT((*g_drv)->StopIO(g_drv, 2u, 1u) == 0);
    UInt64 same_seed = 0u;
    EXPECT((*g_drv)->GetZeroTimeStamp(g_drv, 2u, 2u, &st, &ht, &same_seed) == 0 && same_seed == seed);
    EXPECT((*g_drv)->RemoveDeviceClient(g_drv, 2u, &c2) == 0);
    EXPECT((*g_drv)->StopIO(g_drv, 2u, 2u) == 0);
    EXPECT((*g_drv)->StartIO(g_drv, 2u, 3u) == 0);
    EXPECT((*g_drv)->GetZeroTimeStamp(g_drv, 2u, 3u, &st, &ht, &same_seed) == 0 && same_seed == seed + 1u);
    EXPECT((*g_drv)->StopIO(g_drv, 2u, 3u) == 0);

    a[0] = 1.0f;
    read_cycle(t, a, 512u);
    for (int i = 0; i < 512; ++i) EXPECT(a[i] == 0.0f);

    printf("PASS plugin IO: %u checks (primed cycle %llu, %llu slips)\n",
           g_checks, (unsigned long long)primed_cycle, (unsigned long long)slips);
    return 0;
}
