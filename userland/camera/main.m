// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "CameraClient.h"
#include "CameraFrame.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void printUsage(void)
{
    fprintf(stderr,
            "Usage: muyu-camera --probe [--dump-ppm PREFIX]\n"
            "       muyu-camera (--rear | --front) PATH [--frames N] [--lens 0-1023] [--dump-ppm [PPM]]\n");
}

int main(int argc, const char **argv)
{
    @autoreleasepool {
        MuyuCameraCliOpts opts;
        if (muyuCameraParseArgs(argc, argv, &opts) != 0) {
            printUsage();
            return 2;
        }

        CameraClient *client = [CameraClient new];
        if (![client open]) {
            fprintf(stderr, "Camera open: 0x%x\n", client.lastError);
            return 1;
        }

        const unsigned firstSensor = opts.probe ? kMuyuCameraRear : opts.sensor;
        const unsigned lastSensor = opts.probe ? kMuyuCameraFront : opts.sensor;

        for (unsigned s = firstSensor; s <= lastSensor; ++s) {
            [client close];
            const uint64_t opened = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (![client open] || ![client start:s]) {
                fprintf(stderr, "Camera start: 0x%x\n", client.lastError);
                return 1;
            }
            NSBitmapImageRep *image = nil;
            MuyuCameraLiveLensState at = {0};
            client.fixedLens = (opts.lens != kMuyuCameraLensKeep);
            uint32_t searches = 0;
            BOOL searching = NO;
            double from = 0.0;
            if (opts.lens != kMuyuCameraLensKeep && ![client lens:opts.lens state:&at]) {
                fprintf(stderr, "Camera lens: 0x%x\n", client.lastError);
                return 1;
            }
            const unsigned count = opts.probe ? 1u : opts.frames;
            for (unsigned n = 0; n < count; ++n) {
                NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:10.0];
                do {
                    image = [client frame];
                } while (!image && client.lastError == kIOReturnTimeout &&
                         [deadline timeIntervalSinceNow] > 0);
                if (!image) {
                    fprintf(stderr, "Camera frame: 0x%x\n", client.lastError);
                    return 1;
                }
                const MuyuFocus *f = client.focus;
                const double ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - opened) / 1e6;
                if (!n)
                    printf("first frame at %.0f ms\n", ms);
                const BOOL now = f->state != kMuyuFocusOff && f->state != kMuyuFocusHeld;
                if (now && !searching)
                    from = ms;
                if (f->scans != searches) {
                    printf("focus %u: %.0f-%.0f ms position=%u sharpness=%.4f\n",
                           f->scans, from, ms, f->want, f->sharpness);
                }
                searching = now;
                searches = f->scans;
            }
            if (s == kMuyuCameraRear && [client lens:kMuyuCameraLensKeep state:&at]) {
                printf("lens state=%u position=%u moves=%u stored=%02x%02x,%02x%02x,%02x%02x\n",
                       at.state, at.position, at.moves,
                       at.stored[0], at.stored[1], at.stored[2],
                       at.stored[3], at.stored[4], at.stored[5]);
            }
            if (searches) {
                printf("focus searches=%u sharpness=%.4f cpu=%.0f us/frame\n",
                       searches, client.focus->sharpness, client.focusNs / 1e3 / count);
            }
            if (opts.probe) {
                printf("sensor=%u frame=%ldx%ld\n",
                       s, (long)image.pixelsWide, (long)image.pixelsHigh);
                if (opts.dumpPpm && opts.ppmPath) {
                    char ppmFile[1024];
                    snprintf(ppmFile, sizeof ppmFile, "%s-%s.ppm",
                             opts.ppmPath, s == kMuyuCameraRear ? "rear" : "front");
                    if (muyuCameraSavePpm(ppmFile, client.lastBgra, client.lastStride,
                                          client.lastWidth, client.lastHeight) != 0) {
                        fprintf(stderr, "PPM save failed: %s\n", ppmFile);
                        return 1;
                    }
                }
            } else {
                const int writePng = !(opts.dumpPpm && !opts.ppmPath);
                if (writePng) {
                    NSError *error = nil;
                    NSData *data = [image representationUsingType:NSBitmapImageFileTypePNG
                                                       properties:@{}];
                    NSString *outPath = [NSString stringWithUTF8String:opts.outPath];
                    if (!data || ![data writeToFile:outPath options:NSDataWritingAtomic error:&error]) {
                        fprintf(stderr, "PNG save: %s\n",
                                error.localizedDescription.UTF8String ?: "encoding failed");
                        return 1;
                    }
                }
                if (opts.dumpPpm) {
                    const char *ppmOut = opts.ppmPath ? opts.ppmPath : opts.outPath;
                    if (muyuCameraSavePpm(ppmOut, client.lastBgra, client.lastStride,
                                          client.lastWidth, client.lastHeight) != 0) {
                        fprintf(stderr, "PPM save failed: %s\n", ppmOut);
                        return 1;
                    }
                }
            }
        }
        [client close];
        return 0;
    }
}
