// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone diagnostic only. Keep private APIs out of the prediction client.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <stdio.h>

@protocol TargetInfo
+ (NSString *)aneArchitectureType;
+ (NSString *)aneSubType;
+ (NSString *)aneSubTypeAndVariant;
+ (NSString *)aneSubTypeVariant;
+ (NSString *)aneSubTypeProductVariant;
+ (long long)aneBoardType;
+ (unsigned)numANECores;
+ (unsigned)numANEs;
+ (BOOL)hasANE;
+ (BOOL)isVirtualMachine;
@end

int main(int argc, const char **argv) {
    @autoreleasepool {
        BOOL checkBoard = argc == 3 && (!strcmp(argv[2], "1") || !strcmp(argv[2], "544"));
        if ((argc != 2 && !checkBoard) || (strcmp(argv[1], "h11") && strcmp(argv[1], "h17")))
            return 64;
        io_service_t engine = IOServiceGetMatchingService(kIOMainPortDefault,
                                                          IOServiceMatching("H11ANEIn"));
        if (!engine) return 1;
        id props = CFBridgingRelease(IORegistryEntryCreateCFProperty(
            engine, CFSTR("DeviceProperties"), kCFAllocatorDefault, 0));
        IOObjectRelease(engine);
        if (![props isKindOfClass:NSDictionary.class]) return 2;
        NSString *target = props[@"ANEDevicePropertyTypeANEArchitectureTypeStr"];
        if (![target isKindOfClass:NSString.class]) return 3;
        if (!dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine",
                    RTLD_LAZY | RTLD_LOCAL)) return 4;
        Class<TargetInfo> info = NSClassFromString(@"_ANEDeviceInfo");
        if (![(Class)info respondsToSelector:@selector(aneArchitectureType)] ||
            ![(Class)info respondsToSelector:@selector(aneSubType)]) return 5;
        NSString *arch = [info aneArchitectureType], *subtype = [info aneSubType];
        if (![arch isKindOfClass:NSString.class] || ![subtype isKindOfClass:NSString.class])
            return 6;
        printf("registry=%s subtype=%s architecture=%s\n", target.UTF8String,
               subtype.UTF8String, arch.UTF8String);
        for (NSString *key in @[@"ANECPUSubType", @"ANEVersion", @"ANEMinorVersion",
                                @"ANEHWBoardType", @"ANEHWBoardSubType", @"NumANECores"]) {
            id value = props[[@"ANEDeviceProperty" stringByAppendingString:key]];
            printf("engine.%s=%s\n", key.UTF8String,
                   value ? [[value description] UTF8String] : "missing");
        }
        if ([(Class)info respondsToSelector:@selector(aneSubTypeAndVariant)] &&
            [(Class)info respondsToSelector:@selector(aneSubTypeVariant)] &&
            [(Class)info respondsToSelector:@selector(aneSubTypeProductVariant)] &&
            [(Class)info respondsToSelector:@selector(aneBoardType)] &&
            [(Class)info respondsToSelector:@selector(numANECores)] &&
            [(Class)info respondsToSelector:@selector(numANEs)] &&
            [(Class)info respondsToSelector:@selector(hasANE)]) {
            NSString *variants = [NSString stringWithFormat:@"combined=%@ variant=%@ productVariant=%@",
                                  [info aneSubTypeAndVariant], [info aneSubTypeVariant],
                                  [info aneSubTypeProductVariant]];
            printf("framework.%s board=%lld present=%d engines=%u cores=%u\n",
                   variants.UTF8String, [info aneBoardType], [info hasANE],
                   [info numANEs], [info numANECores]);
        }
        if ([(Class)info respondsToSelector:@selector(isVirtualMachine)])
            printf("framework.virtualMachine=%d\n", [info isVirtualMachine]);
        if (checkBoard) {
            if (![(Class)info respondsToSelector:@selector(aneBoardType)]) return 5;
            long long expected = !strcmp(argv[2], "544") ? 544 : 1;
            // The framework defaults to 1 on a missing answer. Use a
            // distinct sentinel so a missing property cannot pass as type 1.
            void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY | RTLD_LOCAL);
            typedef int64_t (*BoardQuery)(CFStringRef, int64_t);
            BoardQuery query = mg ? (BoardQuery)dlsym(mg, "MGGetSInt64Answer") : NULL;
            if (!query) return 9;
            int64_t board = query(CFSTR("eJGhnVvylF3dMOHBKJzeiw"), -1);
            printf("gestalt.aneBoard=%lld\n", board);
            if (board == -1) return 9;
            if ([info aneBoardType] != expected || board != expected) return 8;
        }
        // A real Mac can append a variant, e.g. h17g for an h17 descriptor.
        return [target isEqualToString:@(argv[1])] && [subtype isEqualToString:target] &&
               [arch hasPrefix:subtype] ? 0 : 7;
    }
}
