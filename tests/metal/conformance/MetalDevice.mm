// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MetalDevice.h"
#import <IOKit/IOKitLib.h>

// What Metal itself does with the driver bundle the accelerator names in the registry; neither is declared in the SDK.
extern "C" void MTLAddDevice(id<MTLDevice> device);
@interface NSObject (MetalDriver)
- (id)initWithAcceleratorPort:(io_service_t)accelerator;
@end

// The bundle's principal class from its own image: the installed driver, which Metal has loaded by now, may have one of the same name.
static Class principalClass(NSURL *bundleURL) {
    CFBundleRef bundle = CFBundleCreate(nullptr, (__bridge CFURLRef)bundleURL);
    if (!bundle || !CFBundleLoadExecutable(bundle)) return nil;
    NSString *name = (__bridge NSString *)CFBundleGetValueForInfoDictionaryKey(bundle, CFSTR("NSPrincipalClass"));
    NSString *symbol = [@"OBJC_CLASS_$_" stringByAppendingString:name ?: @""];
    return (__bridge Class)CFBundleGetDataPointerForName(bundle, (__bridge CFStringRef)symbol);
}

id<MTLDevice> openMetalDevice(NSString *bundlePath, NSString **problem) {
    NSArray<id<MTLDevice>> *installed = MTLCopyAllDevices();   // also makes the table MTLAddDevice adds to
    if (!bundlePath) {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice() ?: installed.firstObject;
        if (!device) *problem = @"the system has no Metal device";
        return device;
    }
    Class driver = principalClass([NSURL fileURLWithPath:bundlePath isDirectory:YES]);
    if (!driver) {
        *problem = [NSString stringWithFormat:@"%@ cannot be loaded, or does not export its principal class", bundlePath];
        return nil;
    }
    id<MTLDevice> device;
    if ([driver instancesRespondToSelector:@selector(initWithAcceleratorPort:)]) {
        io_service_t accelerator = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
        device = [[driver alloc] initWithAcceleratorPort:accelerator];
        IOObjectRelease(accelerator);
    } else {
        device = [[driver alloc] init];
    }
    if (device) MTLAddDevice(device);
    else *problem = [NSString stringWithFormat:@"the class %@ of %@ made no device", driver, bundlePath];
    return device;
}
