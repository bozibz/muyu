// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone compile-only control for our generated single-weight MIL fixtures.
// Do not link private framework calls into the Core ML client or the worker.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>

@protocol MuyuMILDescriptor
+ (id)modelWithMILText:(NSData *)mil weights:(NSDictionary *)weights optionsPlist:(id)options;
@end

@protocol MuyuMILModel
+ (id)inMemoryModelWithDescriptor:(id)descriptor;
- (NSString *)localModelPath;
- (BOOL)compileWithQoS:(unsigned)qos options:(NSDictionary *)options error:(NSError **)error;
@end

static BOOL stage(NSData *data, NSString *path) {
    // The framework can reuse a directory for the same model. Never
    // overwrite an existing file if another run has populated it.
    if ([data writeToFile:path options:NSDataWritingWithoutOverwriting error:NULL])
        return YES;
    return [data isEqualToData:[NSData dataWithContentsOfFile:path]];
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2 || !geteuid()) return 64;
        NSString *dir = [NSString stringWithUTF8String:argv[1]];
        NSData *mil = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@"model.mil"]];
        NSData *weights = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@"weights/weight.bin"]];
        if (!mil.length || !weights.length) return 2;
        if (!dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine",
                    RTLD_LOCAL | RTLD_NOW)) return 3;
        Class<MuyuMILDescriptor> factory = NSClassFromString(@"_ANEInMemoryModelDescriptor");
        Class<MuyuMILModel> models = NSClassFromString(@"_ANEInMemoryModel");
        if (![(Class)factory respondsToSelector:@selector(modelWithMILText:weights:optionsPlist:)] ||
            ![(Class)models respondsToSelector:@selector(inMemoryModelWithDescriptor:)] ||
            ![(Class)models instancesRespondToSelector:@selector(localModelPath)] ||
            ![(Class)models instancesRespondToSelector:@selector(compileWithQoS:options:error:)]) return 3;
        NSDictionary *files = @{@"@model_path/weights/weight.bin": @{@"offset":@0, @"data":weights}};
        id desc = [factory modelWithMILText:mil weights:files optionsPlist:nil];
        if (!desc) return 4;
        id<MuyuMILModel> model = [models inMemoryModelWithDescriptor:desc];
        NSString *path = [model localModelPath];
        if (![path isKindOfClass:NSString.class] || !path.isAbsolutePath) return 4;
        // The in-memory serializer writes net.plist and data. The compiler
        // service also needs the original MIL and its relative blob path.
        NSString *folder = [path stringByAppendingPathComponent:@"weights"];
        if (![NSFileManager.defaultManager createDirectoryAtPath:folder withIntermediateDirectories:YES
                                                     attributes:nil error:NULL] ||
            !stage(weights, [folder stringByAppendingPathComponent:@"weight.bin"]) ||
            !stage(mil, [path stringByAppendingPathComponent:@"model.mil"])) return 5;
        NSError *error = nil;
        if (![model compileWithQoS:QOS_CLASS_USER_INITIATED options:@{} error:&error]) {
            fprintf(stderr, "MIL compile failed: %s\n", error.description.UTF8String ?: "unknown");
            return 6;
        }
        printf("compile_only=1 mil_bytes=%lu weight_bytes=%lu\n",
               (unsigned long)mil.length, (unsigned long)weights.length);
        return 0;
    }
}
