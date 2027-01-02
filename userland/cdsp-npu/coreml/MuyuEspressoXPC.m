// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuEspressoXPC.h"
#import "MuyuAneProtocol.h"
#include "MuyuAneWire.h"
#import "MuyuEspresso.h"
#import <IOKit/IOKitLib.h>
#include <unistd.h>

static NSError *failure(NSString *reason) {
    return [NSError errorWithDomain:@"org.muyu.EspressoRPC"
                               code:1
                           userInfo:@{NSLocalizedDescriptionKey : reason}];
}

// One nonplanar, contiguous row of float32. Never retain a mapped base
// address across a DSP call or block a client surface while waiting on RPC.
static BOOL valid(IOSurface *s, unsigned width) {
    return s && !s.planeCount && s.width == width && s.height == 1 && s.bytesPerElement == 4 &&
           s.elementWidth == 1 && s.elementHeight == 1 && s.bytesPerRow >= 4 * width &&
           s.allocationSize >= s.bytesPerRow;
}

static BOOL transfer(IOSurface *surface, MLMultiArray *array, BOOL read) {
    IOSurfaceLockOptions options = read ? kIOSurfaceLockReadOnly : 0;
    if ([surface lockWithOptions:options seed:NULL])
        return NO;
    void *base = surface.baseAddress;
    if (base)
        memcpy(read ? array.dataPointer : base, read ? base : array.dataPointer, array.count * 4);
    return ![surface unlockWithOptions:options seed:NULL] && base;
}

static MLMultiArray *vector(unsigned width, NSError **error) {
    return [[MLMultiArray alloc] initWithShape:@[ @1, @1, @(width), @1, @1 ]
                                      dataType:MLMultiArrayDataTypeFloat32
                                         error:error];
}

// Each connection owns its model. A dropped connection releases the session.
// Serialize evaluation across connections because the DSP listener is exclusive.
@interface MuyuEspressoSession : NSObject <MuyuEspressoRPC, MuyuModelMethods>
@property pid_t peer;
@property(copy) NSString *directory;
- (uint64_t)submit:(MuyuAneJob)job;
@end

// One resident IOKit binding, held weakly so XPC invalidation drops the surfaces.
static __weak MuyuEspressoSession *resident;
static io_connect_t worker;

@implementation MuyuEspressoSession {
    IOSurface *_input, *_output;
    __weak MuyuEspressoSession *_bound;
    NSString *_cacheID;
    uint64_t _program, _calls;
    NSUUID *_handle;
    MuyuDensePair *_pair;
}
// The URL identifies a pre-staged model. Never open a path supplied by a client.
- (BOOL)accepts:(id)model {
    if (![model isKindOfClass:NSClassFromString(@"_ANEModel")])
        return NO;
    NSURL *url = [(id<MuyuModelObject>)model modelURL];
    return url.isFileURL &&
           [url.path.stringByStandardizingPath isEqual:self.directory.stringByStandardizingPath];
}

- (NSError *)prepare:(id)model {
    if (![self accepts:model])
        return failure(@"Model is not in the staged set");
    if (_pair)
        return nil;
    NSError *error = nil;
    _pair = MuyuLoadEspresso(self.directory, &error);
    if (!_pair)
        return error ?: failure(@"Espresso lowering failed");
    _cacheID = NSUUID.UUID.UUIDString;
    return nil;
}

- (void)compileModel:(id)model
    sandboxExtension:(id)ext
             options:(id)options
                 qos:(unsigned)qos
           withReply:(void (^)(BOOL, NSDictionary *, NSString *, NSError *))reply {
    (void)qos;
    @synchronized(self) {
        NSError *error = ext || (options && ![options isEqual:@{}])
            ? failure(@"Only staged models with default options are supported")
            : [self prepare:model];
        reply(!error, error ? nil : @{}, error ? nil : _cacheID, error);
    }
}

- (void)loadModel:(id)model
    sandboxExtension:(id)ext
             options:(id)options
                 qos:(unsigned)qos
           withReply:(MuyuLoadReply)reply {
    (void)qos;
    @synchronized(self) {
        NSError *error = ext || (options && ![options isEqual:@{}])
            ? failure(@"Only staged models with default options are supported")
            : [self prepare:model];
        @synchronized(MuyuEspressoSession.class) {
            MuyuEspressoSession *owner = resident;
            if (!error && (!worker || (owner && owner != self)))
                error = failure(@"No available frame worker");
            if (!error && !_program) {
                _handle = NSUUID.UUID;
                do {
                    arc4random_buf(&_program, sizeof(_program));
                } while (!_program);
                resident = self;
            }
        }
        if (error)
            reply(NO, nil, 0, 0, 0, 0, 0, nil, error);
        else
            reply(YES, @{}, _program, 0, 1, 1, 1, _cacheID, nil);
    }
}

- (void)loadModelNewInstance:(id)model
                     options:(id)options
             modelInstParams:(id)params
                         qos:(unsigned)qos
                   withReply:(MuyuLoadReply)reply {
    @synchronized(self) {
        if (_program || params) {
            reply(NO, nil, 0, 0, 0, 0, 0, nil, failure(@"Only a single default instance is supported"));
            return;
        }
        [self loadModel:model sandboxExtension:nil options:options qos:qos withReply:reply];
    }
}

- (void)unloadModel:(id)model
            options:(id)options
                qos:(unsigned)qos
          withReply:(void (^)(BOOL, NSError *))reply {
    (void)options;
    (void)qos;
    @synchronized(self) {
        if (!_program || ![self accepts:model] || [(id<MuyuModelObject>)model programHandle] != _program) {
            reply(NO, failure(@"Unknown program"));
            return;
        }
        [self unload:_handle
            withReply:^(BOOL ok) {
                reply(ok, ok ? nil : failure(@"Unload failed"));
            }];
    }
}

- (void)bindProgram:(uint64_t)program
              input:(IOSurface *)input
             output:(IOSurface *)output
          withReply:(void (^)(NSUUID *))reply {
    MuyuEspressoSession *owner;
    @synchronized(MuyuEspressoSession.class) {
        owner = resident;
    }
    if (!owner || owner.peer != self.peer || !program) {
        reply(nil);
        return;
    }
    @synchronized(owner) {
        if (owner->_program != program || !owner->_cacheID || !valid(input, owner->_pair.inputCount) ||
            !valid(output, owner->_pair.outputCount) || input.surfaceID == output.surfaceID) {
            reply(nil);
            return;
        }
        owner->_input = input;
        owner->_output = output;
        _bound = owner;
        reply(owner->_handle);
    }
}

- (void)bind:(NSUUID *)handle
        input:(IOSurface *)input
       output:(IOSurface *)output
    withReply:(void (^)(uint64_t))reply {
    @synchronized(self) {
        if (!worker || ![_handle isEqual:handle] || !valid(input, _pair.inputCount) ||
            !valid(output, _pair.outputCount) || input.surfaceID == output.surfaceID) {
            reply(0);
            return;
        }
        @synchronized(MuyuEspressoSession.class) {
            MuyuEspressoSession *current = resident;
            if (current && current != self) {
                reply(0);
                return;
            }
            _input = input;
            _output = output;
            _calls = 0;
            do {
                arc4random_buf(&_program, sizeof(_program));
            } while (!_program);
            resident = self;
            reply(_program);
        }
    }
}

- (uint64_t)submit:(MuyuAneJob)job {
    @synchronized(self) {
        if (!_program || job.program != _program || job.input != _input.surfaceID ||
            job.output != _output.surfaceID)
            return 0;
        __block uint64_t count = 0;
        [self evaluate:_handle
                 input:_input
                output:_output
             withReply:^(uint64_t calls, NSError *error) {
                 if (!error)
                     count = calls;
             }];
        _calls += count;
        return count;
    }
}

- (void)frameCalls:(NSUUID *)handle withReply:(void (^)(uint64_t))reply {
    @synchronized(self) {
        MuyuEspressoSession *bound = _bound;
        if (bound && bound != self)
            [bound frameCalls:handle withReply:reply];
        else
            reply([_handle isEqual:handle] ? _calls : 0);
    }
}

- (void)loadWithReply:(void (^)(NSUUID *, NSError *))reply {
    @synchronized(self) {
        NSError *error = nil;
        if (!_pair) {
            _pair = MuyuLoadEspresso(self.directory, &error);
            if (_pair)
                _handle = [NSUUID UUID];
        }
        reply(_handle, error);
    }
}

- (void)evaluate:(NSUUID *)handle
           input:(IOSurface *)input
          output:(IOSurface *)output
       withReply:(void (^)(uint64_t, NSError *))reply {
    @synchronized(self) {
        if (![_handle isEqual:handle] || !valid(input, _pair.inputCount) ||
            !valid(output, _pair.outputCount) || input.surfaceID == output.surfaceID) {
            reply(0, failure(@"Invalid model handle or surface layout"));
            return;
        }
        NSError *error = nil;
        MLMultiArray *x = vector(_pair.inputCount, &error);
        MLMultiArray *y = vector(_pair.outputCount, &error);
        if (!x || !y || !transfer(input, x, YES)) {
            reply(0, error ?: failure(@"Cannot read input"));
            return;
        }
        uint64_t calls;
        @synchronized(MuyuEspressoSession.class) {
            uint64_t before = MuyuDensePair.hmxCalls;
            if (![_pair evaluateOnCPUWithInputs:@[ x ] outputs:@[ y ] error:&error]) {
                reply(0, error ?: failure(@"Graph failed"));
                return;
            }
            calls = MuyuDensePair.hmxCalls - before;
        }
        if (!calls || !transfer(output, y, NO)) {
            reply(0, failure(@"Missing HMX execution or output write failed"));
            return;
        }
        reply(calls, nil);
    }
}

- (void)unload:(NSUUID *)handle withReply:(void (^)(BOOL))reply {
    @synchronized(self) {
        BOOL ok = [_handle isEqual:handle];
        if (ok) {
            @synchronized(MuyuEspressoSession.class) {
                if (resident == self)
                    resident = nil;
            }
            _cacheID = nil;
            _calls = 0;
            _program = 0;
            _input = _output = nil;
            _pair = nil;
            _handle = nil;
        }
        reply(ok);
    }
}
@end

@interface MuyuEspressoListener : NSObject <NSXPCListenerDelegate>
@property(strong) NSXPCListener *models;
@property(copy) NSString *directory;
@end
@implementation MuyuEspressoListener
- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection {
    (void)listener;
    if (connection.effectiveUserIdentifier != geteuid())
        return NO;
    MuyuEspressoSession *session = [MuyuEspressoSession new];
    session.directory = self.directory;
    session.peer = connection.processIdentifier;
    connection.exportedObject = session;
    connection.exportedInterface = listener == self.models
                                       ? MuyuModelInterface()
                                       : [NSXPCInterface interfaceWithProtocol:@protocol(MuyuEspressoRPC)];
    [connection resume];
    return YES;
}
@end

static void startWorker(void) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("H11ANEIn"));
    if (!service)
        return;
    CFTypeRef version =
        IORegistryEntryCreateCFProperty(service, CFSTR("muyu-ane-frame-version"), kCFAllocatorDefault, 0);
    if (version && [(__bridge id)version isEqual:@1]) {
        kern_return_t kr = IOServiceOpen(service, mach_task_self(), MuyuAneWorker, &worker);
        if (kr)
            fprintf(stderr, "ANE worker open %x\n", kr);
    }
    if (version)
        CFRelease(version);
    IOObjectRelease(service);
    if (!worker)
        return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        for (;;)
            @autoreleasepool {
                MuyuAneJob job = {0};
                size_t size = sizeof(job);
                kern_return_t kr = IOConnectCallStructMethod(worker, MuyuAneTake, NULL, 0, &job, &size);
                if (kr == kIOReturnTimeout)
                    continue;
                if (kr || size != sizeof(job)) {
                    fprintf(stderr, "ANE dequeue %x size=%zu\n", kr, size);
                    return;
                }
                MuyuEspressoSession *session;
                @synchronized(MuyuEspressoSession.class) {
                    session = resident;
                }
                MuyuAneResult result = {job.sequence, [session submit:job]};
                kr = IOConnectCallStructMethod(worker, MuyuAneFinish, &result, sizeof(result), NULL, NULL);
                if (kr)
                    fprintf(stderr, "ANE complete %x\n", kr);
            }
    });
}

int MuyuServeEspresso(NSString *directory, BOOL models) {
    startWorker();
    if (!directory.isAbsolutePath)
        return 2;
    [MuyuDensePair configureModule:[directory stringByAppendingPathComponent:@"libmuyu_vector.so"]];
    static MuyuEspressoListener *delegate;
    static NSXPCListener *listener;
    delegate = [MuyuEspressoListener new];
    delegate.directory = [directory stringByAppendingPathComponent:@"Standard.mlmodelc"];
    listener = [[NSXPCListener alloc] initWithMachServiceName:MUYU_ESPRESSO_SERVICE];
    listener.delegate = delegate;
    if (models) {
        if (!MuyuModelInterface())
            return 3;
        delegate.models = [[NSXPCListener alloc] initWithMachServiceName:MUYU_MODEL_SERVICE];
        delegate.models.delegate = delegate;
        [delegate.models resume];
    }
    [listener resume];
    dispatch_main();
}
