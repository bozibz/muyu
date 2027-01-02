// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the OS-selected Vision pipeline without specifying a model or device.
#import <Vision/Vision.h>
#import <CoreText/CoreText.h>
#include <stdio.h>
#include <time.h>

static BOOL drawText(CVPixelBufferRef buffer, NSString *text) {
    if (CVPixelBufferLockBaseAddress(buffer, 0)) return NO;
    CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(CVPixelBufferGetBaseAddress(buffer),480,480,8,
        CVPixelBufferGetBytesPerRow(buffer),rgb,kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
    CGColorSpaceRelease(rgb);
    if (ctx) {
        CGContextSetRGBFillColor(ctx,1,1,1,1);
        CGContextFillRect(ctx, CGRectMake(0,0,480,480));
        CTFontRef font = CTFontCreateWithName(CFSTR("Helvetica-Bold"),56,NULL);
        NSAttributedString *value = [[NSAttributedString alloc] initWithString:text
            attributes:@{(__bridge NSString *)kCTFontAttributeName:(__bridge id)font}];
        CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)value);
        double width = CTLineGetTypographicBounds(line,NULL,NULL,NULL);
        if (width > 400) {
            CGFloat scale = 400 / width;
            CGContextTranslateCTM(ctx,40,212);
            CGContextScaleCTM(ctx,scale,scale);
            CGContextSetTextPosition(ctx,0,0);
        } else CGContextSetTextPosition(ctx,40,212);
        CTLineDraw(line,ctx);
        CFRelease(line);
        CFRelease(font);
        CGContextRelease(ctx);
    }
    CVPixelBufferUnlockBaseAddress(buffer,0);
    return ctx != NULL;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 2 && argc != 4) return 64;
        NSString *language = argc == 4 ? [NSString stringWithUTF8String:argv[2]] : @"en-US";
        NSString *expected = argc == 4 ? [NSString stringWithUTF8String:argv[3]] : @"HELLO 123";
        if (!language.length || !expected.length || expected.length > 64) return 64;
        VNRequest *request;
        BOOL detect = !strcmp(argv[1],"detect");
        if (detect && argc != 2) return 64;
        if (detect) request = [VNDetectTextRectanglesRequest new];
        else {
            if (strcmp(argv[1],"fast") && strcmp(argv[1],"accurate")) return 64;
            VNRecognizeTextRequest *read = [VNRecognizeTextRequest new];
            read.recognitionLevel = !strcmp(argv[1],"fast") ? VNRequestTextRecognitionLevelFast :
                                                               VNRequestTextRecognitionLevelAccurate;
            read.recognitionLanguages = @[language];
            request = read;
        }
        CVPixelBufferRef buffer = NULL;
        if (CVPixelBufferCreate(NULL,480,480,kCVPixelFormatType_32BGRA,NULL,&buffer)) return 2;
        if (!drawText(buffer,expected)) { CVPixelBufferRelease(buffer); return 3; }
        VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCVPixelBuffer:buffer options:@{}];
        NSError *error = nil;
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        BOOL ok = [handler performRequests:@[request] error:&error];
        printf("vision=%s revision=%lu results=%lu elapsed=%.3f s\n", argv[1],
               (unsigned long)request.revision,(unsigned long)request.results.count,
               (clock_gettime_nsec_np(CLOCK_MONOTONIC)-start)/1e9);
        CVPixelBufferRelease(buffer);
        if (!ok) { fprintf(stderr,"%s\n",error.description.UTF8String); return 4; }
        for (VNRectangleObservation *obs in request.results) {
            CGRect box = obs.boundingBox;
            printf("box=%.3f,%.3f,%.3f,%.3f\n",box.origin.x,box.origin.y,box.size.width,box.size.height);
            if (detect) {
                if (CGRectContainsPoint(box,CGPointMake(0.35,0.5))) return 0;
            } else {
                NSString *text = [[(VNRecognizedTextObservation *)obs topCandidates:1] firstObject].string;
                printf("text=%s\n",text.UTF8String ?: "");
                if ([text isEqualToString:expected]) return 0;
            }
        }
        return 5;
    }
}
