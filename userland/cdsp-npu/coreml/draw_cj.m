// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generate a single 100x32 binary16 test line independently of the recognizer.
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 3) return 64;
        NSString *text = [NSString stringWithUTF8String:argv[1]];
        if (!text.length) return 1;
        uint8_t pixels[3200];
        CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
        CGContextRef ctx = CGBitmapContextCreate(pixels,100,32,8,100,gray,(CGBitmapInfo)kCGImageAlphaNone);
        CGColorSpaceRelease(gray);
        if (!ctx) return 2;
        CGContextSetGrayFillColor(ctx,1,1);
        CGContextFillRect(ctx,CGRectMake(0,0,100,32));
        CGContextSetGrayFillColor(ctx,0,1);
        CTFontRef font = CTFontCreateWithName(CFSTR("PingFangSC-Medium"),24,NULL);
        NSAttributedString *value = [[NSAttributedString alloc] initWithString:text
            attributes:@{(__bridge NSString *)kCTFontAttributeName:(__bridge id)font}];
        CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)value);
        double width = CTLineGetTypographicBounds(line,NULL,NULL,NULL);
        CGContextSetTextPosition(ctx,2,7);
        CTLineDraw(line,ctx);
        CFRelease(line);
        CFRelease(font);
        CGContextRelease(ctx);
        if (width > 96) return 3;
        _Float16 samples[3200];
        for (unsigned i = 0; i < 3200; ++i) samples[i] = pixels[i]/127.5f-1;
        NSData *data = [NSData dataWithBytes:samples length:sizeof(samples)];
        return [data writeToFile:@(argv[2]) atomically:YES] ? 0 : 4;
    }
}
