// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuAneProtocol.h"
#include "MuyuAneWire.h"
#import "MuyuEspressoXPC.h"
#import <IOKit/IOKitLib.h>

static IOSurface *surface(unsigned width) {
    return [[IOSurface alloc] initWithProperties:@{
        IOSurfacePropertyKeyWidth : @(width),
        IOSurfacePropertyKeyHeight : @1,
        IOSurfacePropertyKeyBytesPerElement : @4
    }];
}

static NSXPCConnection *connectService(void) {
    NSXPCConnection *c = [[NSXPCConnection alloc] initWithMachServiceName:MUYU_ESPRESSO_SERVICE
                                                                  options:NSXPCConnectionPrivileged];
    c.remoteObjectInterface = [NSXPCInterface interfaceWithProtocol:@protocol(MuyuEspressoRPC)];
    [c resume];
    return c;
}

static id<MuyuEspressoRPC> proxy(NSXPCConnection *c) {
    return [c synchronousRemoteObjectProxyWithErrorHandler:^(NSError *e) {
        fprintf(stderr, "Connection error %s\n", e.description.UTF8String);
        exit(20);
    }];
}

static BOOL rejected(id<MuyuEspressoRPC> rpc, NSUUID *handle, IOSurface *x, IOSurface *y) {
    __block BOOL failed = NO;
    [rpc evaluate:handle
            input:x
           output:y
        withReply:^(uint64_t calls, NSError *e) {
            failed = !calls && [e.domain isEqual:@"org.muyu.EspressoRPC"];
        }];
    return failed;
}

static dispatch_semaphore_t completion;
static void complete(void *context, IOReturn status) {
    (void)context;
    if (!status)
        dispatch_semaphore_signal(completion);
}

static int run(BOOL frames) {
    NSData *data = [NSData dataWithContentsOfFile:@"digits.json"];
    NSArray *cases = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL] : nil;
    if (cases.count != 100)
        return 1;
    NSXPCConnection *connection = connectService();
    id<MuyuEspressoRPC> rpc = proxy(connection);
    __block NSUUID *handle = nil;
    __block uint64_t program = 0;
    NSDictionary *first = cases.firstObject;
    NSUInteger width = [first[@"pixels"] count], count = [first[@"scores"] count];
    if (!width || width > 4096 || !count || count > 4096)
        return 1;
    IOSurface *x = surface((unsigned)width), *y = surface((unsigned)count);
    NSXPCConnection *control = nil;
    id<MuyuModelMethods> daemon = nil;
    id<MuyuModelObject> model = nil;
    if (getenv("MUYU_ANE_MODELS")) {
        frames = YES;
        NSXPCInterface *iface = MuyuModelInterface();
        if (!iface)
            return 21;
        control = [[NSXPCConnection alloc] initWithMachServiceName:MUYU_MODEL_SERVICE
                                                           options:NSXPCConnectionPrivileged];
        control.remoteObjectInterface = iface;
        [control resume];
        daemon = (id)proxy(control);
        Class<MuyuModelObject> type = (Class)NSClassFromString(@"_ANEModel");
        NSURL *url = [NSURL fileURLWithPath:[NSFileManager.defaultManager.currentDirectoryPath
                                                stringByAppendingPathComponent:@"Standard.mlmodelc"]];
        model = [type modelAtURL:url key:nil];
        if (!model)
            return 22;
        id otherModel = [type modelAtURL:url.URLByDeletingLastPathComponent key:nil];
        __block BOOL refused = NO;
        [daemon compileModel:otherModel
            sandboxExtension:nil
            options:@{}
            qos:0
            withReply:^(BOOL ok, NSDictionary *attrs, NSString *cid, NSError *e) {
                refused = !ok && !attrs && !cid && e != nil;
            }];
        if (!otherModel || !refused)
            return 25;
        __block NSString *cache = nil;
        [daemon compileModel:model
            sandboxExtension:nil
            options:@{}
            qos:0
            withReply:^(BOOL ok, NSDictionary *attrs, NSString *cid, NSError *e) {
                if (e)
                    fprintf(stderr, "compile %s\n", e.description.UTF8String);
                if (ok && attrs && !e)
                    cache = cid;
            }];
        if (!cache.length)
            return 23;
        [daemon loadModel:model
            sandboxExtension:nil
            options:@{}
            qos:0
            withReply:^(BOOL ok, NSDictionary *attrs, uint64_t token, uint64_t intermediate, int8_t depth,
                        uint32_t inputs, uint32_t outputs, NSString *cid, NSError *e) {
                (void)intermediate;
                if (e)
                    fprintf(stderr, "load %s\n", e.description.UTF8String);
                if (ok && attrs && !e && depth > 0 && inputs == 1 && outputs == 1 && [cache isEqual:cid])
                    program = token;
            }];
        if (!program)
            return 24;
        refused = NO;
        [daemon loadModelNewInstance:model
            options:@{}
            modelInstParams:nil
            qos:0
            withReply:^(BOOL ok, NSDictionary *attrs, uint64_t token, uint64_t intermediate, int8_t depth,
                        uint32_t inputs, uint32_t outputs, NSString *cid, NSError *e) {
                refused =
                    !ok && !attrs && !token && !intermediate && !depth && !inputs && !outputs && !cid && e;
            }];
        if (!refused)
            return 26;
        model.programHandle = program;
        __block NSUUID *invalid = nil;
        [rpc bindProgram:program
                   input:surface(width == 1 ? 2 : (unsigned)width - 1)
                  output:y
               withReply:^(NSUUID *token) {
                   invalid = token;
               }];
        if (invalid)
            return 27;
        [rpc bindProgram:program
                   input:x
                  output:y
               withReply:^(NSUUID *token) {
                   handle = token;
               }];
    } else
        [rpc loadWithReply:^(NSUUID *token, NSError *e) {
            if (e)
                fprintf(stderr, "%s\n", e.description.UTF8String);
            handle = token;
        }];
    if (!handle || !x || !y)
        return 2;
    NSXPCConnection *other = connectService();
    if (!rejected(proxy(other), handle, x, y) || !rejected(rpc, handle, surface(width == 1 ? 2 : (unsigned)width - 1), y))
        return 3;
    [other invalidate];
    uint64_t total = 0;
    io_connect_t device = 0;
    IONotificationPortRef port = NULL;
    if (frames) {
        io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("H11ANEIn"));
        if (!s)
            return 9;
        kern_return_t kr = IOServiceOpen(s, mach_task_self(), 0, &device);
        IOObjectRelease(s);
        if (kr) {
            fprintf(stderr, "open %x\n", kr);
            return 10;
        }
        if (!daemon)
            [rpc bind:handle
                    input:x
                   output:y
                withReply:^(uint64_t value) {
                    program = value;
                }];
        if (!program)
            return 11;
        port = IONotificationPortCreate(kIOMainPortDefault);
        if (!port)
            return 12;
        completion = dispatch_semaphore_create(0);
        IONotificationPortSetDispatchQueue(port, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0));
    }
    MuyuAneFrame f = {0};
    for (NSDictionary *item in cases) {
        NSArray *pixels = item[@"pixels"], *scores = item[@"scores"];
        if (pixels.count != width || scores.count != count || [x lockWithOptions:0 seed:NULL])
            return 4;
        for (unsigned i = 0; i < width; ++i)
            ((float *)x.baseAddress)[i] = [pixels[i] floatValue];
        if ([x unlockWithOptions:0 seed:NULL])
            return 5;
        __block uint64_t calls = 0;
        if (frames) {
            f.program = program;
            f.transaction = total + 1;
            f.inputs = f.outputs = 1;
            f.surfaces[0] = x.surfaceID;
            f.surfaces[1] = y.surfaceID;
            uint64_t refs[8] = {0, (uint64_t)complete};
            kern_return_t kr =
                IOConnectCallAsyncStructMethod(device, MuyuAneExecute, IONotificationPortGetMachPort(port),
                                               refs, 8, &f, sizeof(f), NULL, NULL);
            if (kr) {
                fprintf(stderr, "submit %x\n", kr);
                // Wait for the session lock before the launcher tears down
                // the service. A kernel timeout can precede listener shutdown.
                if (daemon)
                    [daemon unloadModel:model
                        options:@{}
                        qos:0
                        withReply:^(BOOL ok, NSError *e) {
                            (void)ok;
                            (void)e;
                        }];
                else
                    [rpc unload:handle
                        withReply:^(BOOL ok) {
                            (void)ok;
                        }];
                return 13;
            }
            if (dispatch_semaphore_wait(completion, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)))
                return 14;
            [rpc frameCalls:handle
                  withReply:^(uint64_t value) {
                      if (value > total)
                          calls = value - total;
                  }];
        } else
            [rpc evaluate:handle
                    input:x
                   output:y
                withReply:^(uint64_t count, NSError *e) {
                    if (e)
                        fprintf(stderr, "%s\n", e.description.UTF8String);
                    else
                        calls = count;
                }];
        if (!calls || [y lockWithOptions:kIOSurfaceLockReadOnly seed:NULL])
            return 6;
        total += calls;
        BOOL match = YES;
        for (unsigned i = 0; i < count; ++i)
            match &= ((float *)y.baseAddress)[i] == [scores[i] floatValue];
        if ([y unlockWithOptions:kIOSurfaceLockReadOnly seed:NULL] || !match)
            return 7;
    }
    __block BOOL removed = NO;
    if (daemon) {
        [daemon unloadModel:model
            options:@{}
            qos:0
            withReply:^(BOOL ok, NSError *e) {
                if (e)
                    fprintf(stderr, "unload %s\n", e.description.UTF8String);
                removed = ok && !e;
            }];
        __block BOOL stale = NO;
        [daemon unloadModel:model
            options:@{}
            qos:0
            withReply:^(BOOL ok, NSError *e) {
                stale = !ok && e != nil;
            }];
        if (!stale)
            return 28;
        if (removed)
            printf("_ANEModel compile/load/unload OK untrusted/duplicate/stale rejected ");
    } else
        [rpc unload:handle
            withReply:^(BOOL ok) {
                removed = ok;
            }];
    if (!removed || !rejected(rpc, handle, x, y))
        return 8;
    if (frames) {
        uint64_t refs[8] = {0, (uint64_t)complete};
        kern_return_t kr = IOConnectCallAsyncStructMethod(
            device, MuyuAneExecute, IONotificationPortGetMachPort(port), refs, 8, &f, sizeof(f), NULL, NULL);
        if (kr != kIOReturnError)
            return 15;
        IOServiceClose(device);
        IONotificationPortDestroy(port);
        printf("H11ANEIn async completions=100 ");
    }
    [control invalidate];
    [connection invalidate];
    printf("XPC IOSurface scores=%lu/%lu HMX=%llu cross-client/layout/stale rejected\n",
           (unsigned long)(count * cases.count), (unsigned long)(count * cases.count),
           (unsigned long long)total);
    return 0;
}

int main(void) {
    @autoreleasepool {
        return run(getenv("MUYU_ANE_FRAMES") != NULL);
    }
}
