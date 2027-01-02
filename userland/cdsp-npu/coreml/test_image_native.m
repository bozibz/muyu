// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <IOSurface/IOSurfaceObjC.h>
#include <dlfcn.h>

@protocol ImageClient
- (NSDictionary *)modelAttributes;
+ (id)sharedConnection;
+ (id)modelAtURL:(NSURL *)url key:(id)key;
- (BOOL)compileModel:(id)model options:(NSDictionary *)options qos:(unsigned)qos error:(NSError **)error;
+ (id)modelAtURLWithCacheURLIdentifier:(NSURL *)url key:(id)key cacheURLIdentifier:(NSString *)identifier;
+ (id)objectWithIOSurface:(IOSurfaceRef)surface;
+ (id)requestWithInputs:(NSArray *)inputs inputIndices:(NSArray *)ii outputs:(NSArray *)outputs
          outputIndices:(NSArray *)oi procedureIndex:(NSNumber *)procedure;
- (BOOL)loadModel:(id)model options:(NSDictionary *)options qos:(unsigned)qos error:(NSError **)error;
- (BOOL)unloadModel:(id)model options:(NSDictionary *)options qos:(unsigned)qos error:(NSError **)error;
- (BOOL)evaluateWithModel:(id)model options:(NSDictionary *)options request:(id)request
                      qos:(unsigned)qos error:(NSError **)error;
@end

BOOL MuyuNativeImage(NSString *asset, NSString *path, IOSurface *input, NSArray<IOSurface *> *outputs, NSError **error) {
    if (!dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_NOW))
        return NO;
    Class<ImageClient> models = (Class)NSClassFromString(@"_ANEModel");
    Class<ImageClient> clients = (Class)NSClassFromString(@"_ANEClient");
    Class<ImageClient> surfaces = (Class)NSClassFromString(@"_ANEIOSurfaceObject");
    Class<ImageClient> requests = (Class)NSClassFromString(@"_ANERequest");
    id<ImageClient> client = [clients sharedConnection];
    NSString *variant = asset.stringByDeletingLastPathComponent;
    NSString *identifier = [NSString stringWithFormat:@"%@_%@", variant.stringByDeletingLastPathComponent.lastPathComponent,
                             variant.lastPathComponent];
    NSURL *url = [NSURL fileURLWithPath:path];
    id<ImageClient> model = asset ? [models modelAtURLWithCacheURLIdentifier:url key:nil cacheURLIdentifier:identifier]
                                  : [models modelAtURL:url key:nil];
    if (!asset && (!model || ![client compileModel:model options:@{} qos:21 error:error])) return NO;
    id src = [surfaces objectWithIOSurface:(__bridge IOSurfaceRef)input];
    if (!model || !src || !client || !requests) return NO;
    NSMutableArray *dest = [NSMutableArray array], *indices = [NSMutableArray array];
    for (IOSurface *output in outputs) {
        id surface = [surfaces objectWithIOSurface:(__bridge IOSurfaceRef)output];
        if (!surface) return NO;
        [indices addObject:@(dest.count)];
        [dest addObject:surface];
    }
    id request = [requests requestWithInputs:@[src] inputIndices:@[@0] outputs:dest
                              outputIndices:indices procedureIndex:@0];
    if (!request) return NO;

    if (![client loadModel:model options:@{} qos:21 error:error]) return NO;
    puts("ANE loaded");
    if (getenv("MUYU_IMAGE_DESCRIBE") && [(id)model respondsToSelector:@selector(modelAttributes)]) {
        NSDictionary *attrs = [model modelAttributes];
        NSDictionary *desc = attrs[@"ANEFModelDescription"];
        NSLog(@"program inputs=%@ outputs=%@ procedures=%@",
              desc[@"kANEFModelInputSymbolsArrayKey"], desc[@"kANEFModelOutputSymbolsArrayKey"],
              desc[@"kANEFModelProcedureNameToIDMapKey"]);
        for (NSDictionary *network in attrs[@"NetworkStatusList"]) {
            for (NSString *key in @[@"LiveInputList", @"LiveOutputList"]) {
                for (NSDictionary *port in network[key])
                    NSLog(@"%@ name=%@ symbol=%@ type=%@ row=%@ planes=%@", key, port[@"Name"],
                          port[@"Symbol"], port[@"Type"], port[@"RowStride"], port[@"PlaneCount"]);
            }
        }
    }
    BOOL ok = [client evaluateWithModel:model options:@{} request:request qos:21 error:error];
    NSError *cleanup = nil;
    if (![client unloadModel:model options:@{} qos:21 error:&cleanup]) {
        if (ok && error) *error = cleanup;
        return NO;
    }
    return ok;
}
