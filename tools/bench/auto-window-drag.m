// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reconstructed auto-window-drag benchmark for Xiaomi Pad 7 Pro (muyu).
// Parameters match winF-phase1-12g exact0: 960x680 window, r=130.1, center=(320.0,222.5), 13s at 120 Hz.
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <math.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static double gDuration = 13.0;
static const double gRadius = 130.1;
static const CGFloat gWinW = 960.0;
static const CGFloat gWinH = 680.0;
static const double gCenterX = 320.0;
static const double gCenterY = 222.5;

@interface DragDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property (strong) NSWindow *win;
@property BOOL manual;
@property NSPoint previousOrigin;
@property (strong) NSTimer *timer;
@property double startTime;
@property uint64_t ticks;
@property uint64_t commits;
#ifdef MUYU_PROBE_MEDIA
@property double previousTick;
@property NSMutableArray<NSNumber *> *gaps;
#endif
@end

@implementation DragDelegate
- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    NSRect frame = NSMakeRect(gCenterX + gRadius, gCenterY, gWinW, gWinH);
    self.win = [[NSWindow alloc] initWithContentRect:frame
                                           styleMask:(NSWindowStyleMaskTitled |
                                                      NSWindowStyleMaskClosable |
                                                      NSWindowStyleMaskResizable)
                                             backing:NSBackingStoreBuffered
                                               defer:NO];
    [self.win setTitle:@"auto-window-drag"];
    NSView *v = self.win.contentView;
    [v setWantsLayer:YES];
    v.layer.backgroundColor = [NSColor colorWithRed:0.12 green:0.18 blue:0.28 alpha:1.0].CGColor;
#ifdef MUYU_PROBE_MEDIA
    self.gaps = [NSMutableArray array];
    [self.win orderFrontRegardless];
#else
    [self.win makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
#endif

    if (self.manual) {
        // AppKit can coalesce notifications. Observe actual changes only. No
        // automated moves, event injection, timer or position data in this mode.
        [self.win setTitle:@"Drag this title bar with one finger — close when done"];
        [self.win setReleasedWhenClosed:NO];
        self.previousOrigin = self.win.frame.origin;
        self.win.delegate = self;
        printf("begin %llu\n", (unsigned long long)mach_absolute_time());
        fflush(stdout);
        return;
    }

    self.startTime = CACurrentMediaTime();
    self.ticks = 0;
    self.commits = 0;
    fprintf(stdout, "AUTO_DRAG_START dur=%.2f radius=%.1f size=%.0fx%.0f center=%.1f,%.1f t=%.6f\n",
            gDuration, gRadius, gWinW, gWinH, gCenterX, gCenterY, self.startTime);
    fflush(stdout);

    __weak typeof(self) ws = self;
    self.timer = [NSTimer timerWithTimeInterval:(1.0 / 120.0) repeats:YES block:^(NSTimer *t) {
        (void)t;
        typeof(self) s = ws;
        if (!s) return;
        double now = CACurrentMediaTime();
        double elapsed = now - s.startTime;
        if (elapsed >= gDuration) {
            [s.timer invalidate];
            fprintf(stdout, "AUTO_DRAG_DONE elapsed=%.4f ticks=%llu commits=%llu hz=%.2f\n",
                    elapsed, (unsigned long long)s.ticks, (unsigned long long)s.commits,
                    elapsed > 0 ? (double)s.ticks / elapsed : 0.0);
            fflush(stdout);
#ifdef MUYU_PROBE_MEDIA
            NSArray<NSNumber *> *sorted = [s.gaps sortedArrayUsingSelector:@selector(compare:)];
            if (sorted.count) {
                double median = sorted[sorted.count/2].doubleValue;
                double p95 = sorted[(sorted.count*95+99)/100-1].doubleValue;
                unsigned long slow = 0;
                for (NSNumber *value in sorted) slow += value.doubleValue > 1000./60.;
                printf("APP_GAPS n=%lu p50_ms=%.4f p95_ms=%.4f over_60hz=%lu\n",
                       (unsigned long)sorted.count, median, p95, slow);
                fflush(stdout);
            }
#endif
            [NSApp terminate:nil];
            return;
        }
#ifdef MUYU_PROBE_MEDIA
        if (s.previousTick) [s.gaps addObject:@(1000.0 * (now - s.previousTick))];
        s.previousTick = now;
#endif
        double angle = elapsed * 2.0 * M_PI * 0.65;
        CGFloat x = gCenterX + cos(angle) * gRadius;
        CGFloat y = gCenterY + sin(angle) * gRadius;
        [s.win setFrameOrigin:NSMakePoint(x, y)];
        s.ticks++;
        s.commits++;
    }];
    [[NSRunLoop mainRunLoop] addTimer:self.timer forMode:NSRunLoopCommonModes];
}

- (void)windowDidMove:(NSNotification *)notification {
    if (!self.manual || notification.object != self.win) return;
    const uint64_t now = mach_absolute_time();
    NSPoint origin = self.win.frame.origin;
    if (NSEqualPoints(origin, self.previousOrigin)) return;
    self.previousOrigin = origin;
    printf("move %llu\n", (unsigned long long)now);
}

- (void)windowWillClose:(NSNotification *)notification {
    if (!self.manual || notification.object != self.win) return;
    self.manual = NO;  // Termination may synchronously deliver another close notification.
    printf("end %llu\n", (unsigned long long)mach_absolute_time());
    fflush(stdout);
    [NSApp terminate:nil];
}
@end

int main(int argc, const char *argv[]) {
    const BOOL manual = argc == 2 && strcmp(argv[1], "--finger") == 0;
    if (argc > 1 && !manual) {
        double d = atof(argv[1]);
        if (d > 0.5 && d < 600.0) gDuration = d;
    }
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
#ifdef MUYU_PROBE_MEDIA
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
#else
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
#endif
        DragDelegate *del = [[DragDelegate alloc] init];
        del.manual = manual;
        [app setDelegate:del];
        [app run];
    }
    return 0;
}
