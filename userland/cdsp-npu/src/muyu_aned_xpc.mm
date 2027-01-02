/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal Apple ANE Mach/XPC boundary. Unsupported model operations fail
 * explicitly until the MIL lowerer is connected to MuyuNpuGraph. */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#import "../coreml/MuyuEspressoXPC.h"

@protocol MuyuDeviceInfo
+ (BOOL)hasANE;
+ (BOOL)isVirtualMachine;
+ (unsigned)numANEs;
+ (unsigned)numANECores;
@end

static NSError *unsupported(NSString *operation)
{
    return [NSError errorWithDomain:@"org.muyu.aned" code:25
                            userInfo:@{NSLocalizedDescriptionKey:
                                       [NSString stringWithFormat:@"%@ is not lowered yet", operation]}];
}

@interface MuyuAneXpcServer : NSObject <NSXPCListenerDelegate>
@property(nonatomic, strong) NSXPCInterface *pubIface;
@property(nonatomic, strong) NSXPCInterface *privIface;
@property(nonatomic, strong) NSXPCListener *pubListener;
@property(nonatomic, strong) NSXPCListener *privListener;
@property(nonatomic, strong) NSXPCListener *userListener;
@end

@implementation MuyuAneXpcServer
- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection
{
    NSXPCInterface *iface = listener == self.privListener && self.privIface ? self.privIface : self.pubIface;
    if (!iface) return NO;
    connection.exportedInterface = iface;
    connection.exportedObject = self;
    [connection resume];
    return YES;
}

- (void)echo:(NSString *)msg withReply:(void (^)(BOOL, NSError *))reply
{
    (void)msg;
    if (reply) reply(YES, nil);
}
- (void)beginRealTimeTaskWithReply:(void (^)(BOOL, NSError *))reply
{
    if (reply) reply(YES, nil);
}
- (void)endRealTimeTaskWithReply:(void (^)(BOOL, NSError *))reply
{
    if (reply) reply(YES, nil);
}
- (void)compileModel:(id)model sandboxExtension:(id)sandboxExtension options:(id)options
                 qos:(unsigned int)qos
           withReply:(void (^)(BOOL, NSDictionary *, NSString *, NSError *))reply
{
    (void)model; (void)sandboxExtension; (void)options; (void)qos;
    if (reply) reply(NO, nil, nil, unsupported(@"compileModel"));
}
- (void)loadModel:(id)model sandboxExtension:(id)sandboxExtension options:(id)options
              qos:(unsigned int)qos
        withReply:(void (^)(BOOL, NSDictionary *, uint64_t, uint64_t, int8_t,
                            uint32_t, uint32_t, NSString *, NSError *))reply
{
    (void)model; (void)sandboxExtension; (void)options; (void)qos;
    if (reply) reply(NO, nil, 0, 0, 0, 0, 0, nil, unsupported(@"loadModel"));
}
- (void)loadModelNewInstance:(id)model options:(id)options modelInstParams:(id)params
                         qos:(unsigned int)qos
                   withReply:(void (^)(BOOL, NSDictionary *, uint64_t, uint64_t, int8_t,
                                       uint32_t, uint32_t, NSString *, NSError *))reply
{
    (void)model; (void)options; (void)params; (void)qos;
    if (reply) reply(NO, nil, 0, 0, 0, 0, 0, nil, unsupported(@"loadModelNewInstance"));
}
@end

static void describeDiscovery(void)
{
    for (NSString *name in @[@"ANEDriver", @"H11ANEIn"]) {
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(name.UTF8String));
        if (!service) {
            printf("%s absent\n", name.UTF8String);
            continue;
        }
        id props = CFBridgingRelease(IORegistryEntryCreateCFProperty(service, CFSTR("DeviceProperties"),
                                                                    kCFAllocatorDefault, 0));
        printf("%s DeviceProperties=%s\n", name.UTF8String, [props description].UTF8String ?: "absent");
        IOObjectRelease(service);
    }
    // Read-only comparison against the capability queried by the non-VM
    // AppleNeuralEngine framework on the reference Mac. Never force its value.
    void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_NOW);
    using BoolAnswer = Boolean (*)(CFStringRef);
    auto query = mg ? reinterpret_cast<BoolAnswer>(dlsym(mg, "MGGetBoolAnswer")) : nullptr;
    Class<MuyuDeviceInfo> info = (Class)NSClassFromString(@"_ANEDeviceInfo");
    printf("isVM=%d MG_ANE=%d\n",
           [(id)info respondsToSelector:@selector(isVirtualMachine)] ? (int)[info isVirtualMachine] : -1,
           query ? (int)query(CFSTR("+N9mZUAHooNvMiQnjeTJ8g")) : -1);
}

// Read the running OS protocol without registering any Mach service.
static void describeProtocol(Protocol *proto)
{
    if (!proto) return;
    printf("protocol %s\n", protocol_getName(proto));
    for (int required = 0; required <= 1; ++required) {
        unsigned count = 0;
        auto methods = protocol_copyMethodDescriptionList(proto, required, YES, &count);
        for (unsigned i = 0; i < count; ++i)
            printf("  %s %s\n", sel_getName(methods[i].name), methods[i].types ?: "");
        free(methods);
    }
    unsigned count = 0;
    Protocol *__unsafe_unretained *parents = protocol_copyProtocolList(proto, &count);
    for (unsigned i = 0; i < count; ++i)
        if (parents[i] != @protocol(NSObject)) describeProtocol(parents[i]);
    free(parents);
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc == 3 && (!strcmp(argv[1], "--espresso") || !strcmp(argv[1], "--espresso-ane")))
            return MuyuServeEspresso([NSString stringWithUTF8String:argv[2]], !strcmp(argv[1], "--espresso-ane"));
        bool describe = argc == 2 && !strcmp(argv[1], "--interfaces");
        if (!describe && argc != 1)
            return 2;
        void *ane = dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_NOW);
        if (!ane) {
            fprintf(stderr, "muyu-aned-xpc: AppleNeuralEngine.framework unavailable\n");
            return describe ? 1 : 0;
        }
        using InterfaceFn = NSXPCInterface *(*)(void);
        InterfaceFn pub_fn = reinterpret_cast<InterfaceFn>(dlsym(RTLD_DEFAULT, "_ANEDaemonInterface"));
        InterfaceFn priv_fn = reinterpret_cast<InterfaceFn>(dlsym(RTLD_DEFAULT, "_ANEDaemonInterfacePrivate"));
        if (!pub_fn) {
            fprintf(stderr, "muyu-aned-xpc: _ANEDaemonInterface unavailable\n");
            return describe ? 1 : 0;
        }
        MuyuAneXpcServer *server = [MuyuAneXpcServer new];
        server.pubIface = pub_fn();
        server.privIface = priv_fn ? priv_fn() : nil;
        if (describe) {
            Class<MuyuDeviceInfo> info = (Class)NSClassFromString(@"_ANEDeviceInfo");
            if (info && [(id)info respondsToSelector:@selector(hasANE)] &&
                [(id)info respondsToSelector:@selector(numANEs)] &&
                [(id)info respondsToSelector:@selector(numANECores)]) {
                printf("hasANE=%d numANEs=%u numANECores=%u\n",
                       [info hasANE], [info numANEs], [info numANECores]);
            }
            describeDiscovery();
            describeProtocol(server.pubIface.protocol);
            describeProtocol(server.privIface.protocol);
            return server.pubIface.protocol ? 0 : 1;
        }
        server.pubListener = [[NSXPCListener alloc] initWithMachServiceName:@"com.apple.appleneuralengine"];
        server.privListener = [[NSXPCListener alloc] initWithMachServiceName:@"com.apple.appleneuralengine.private"];
        server.userListener = [[NSXPCListener alloc] initWithMachServiceName:@"com.apple.aneuserd"];
        server.pubListener.delegate = server;
        server.privListener.delegate = server;
        server.userListener.delegate = server;
        [server.pubListener resume];
        [server.privListener resume];
        [server.userListener resume];
        fprintf(stderr, "muyu-aned-xpc: MachServices active, model lowering unavailable\n");
        dispatch_main();
    }
    return 0;
}
