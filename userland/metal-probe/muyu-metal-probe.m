// SPDX-License-Identifier: BSD-2-Clause-Patent
// muyu-metal-probe: TurnipMetal / NativeAdrenoMetalV2 discovery, capability,
// bundle validation, IORegistry snapshot, and GPU stress/sanity probe for muyu (SM8635).
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <Security/Security.h>
#import <dlfcn.h>
#import <errno.h>
#import <mach-o/dyld.h>
#import <objc/runtime.h>
#import <spawn.h>
#import <sys/stat.h>
#import <sys/wait.h>
#import <unistd.h>

extern char **environ;
extern void reportRegistry(io_service_t service);

static const char *text(NSString *s) { return s.UTF8String ?: "(absent)"; }

static NSString *property(io_service_t service, CFStringRef key)
{
    id value = CFBridgingRelease(IORegistryEntryCreateCFProperty(service, key, NULL, 0));
    return [value isKindOfClass:NSString.class] ? value : nil;
}

static BOOL isMuyuPlugin(NSString *name)
{
    return [name isEqualToString:@"TurnipMetal"] ||
           [name isEqualToString:@"NativeAdrenoMetalV2"];
}

static void matched(void *context, io_iterator_t iterator)
{
    io_service_t *found = context;
    io_service_t service;
    while ((service = IOIteratorNext(iterator))) {
        if (*found) IOObjectRelease(service);
        else *found = service;
    }
    if (*found) CFRunLoopStop(CFRunLoopGetCurrent());
}

static io_service_t accelerator(const char *phase)
{
    io_service_t service = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching("AGXAccelerator"));
    fprintf(stderr, "METAL-PROBE %s pid=%d accelerator=%s\n",
            phase, getpid(), service ? "present" : "waiting");
    if (service) return service;
    IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
    if (!port) return IO_OBJECT_NULL;
    CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(port), kCFRunLoopDefaultMode);
    io_iterator_t iterator = IO_OBJECT_NULL;
    kern_return_t status = IOServiceAddMatchingNotification(
        port, kIOFirstMatchNotification,
        IOServiceMatching("AGXAccelerator"), matched, &service, &iterator);
    if (status == KERN_SUCCESS) {
        matched(&service, iterator);
        if (!service) CFRunLoopRun();
        IOObjectRelease(iterator);
    } else {
        fprintf(stderr, "METAL-PROBE %s matching error=%#x\n", phase, status);
    }
    IONotificationPortDestroy(port);
    return service;
}

static void drainUnused(void *context, io_iterator_t it)
{
    (void)context;
    io_service_t service;
    while ((service = IOIteratorNext(it))) IOObjectRelease(service);
}

static void interest(void *context, io_service_t service, natural_t type, void *argument)
{
    (void)context;
    (void)service;
    (void)type;
    (void)argument;
}

static void checkDiscovery(io_service_t target, const char *domain)
{
    mach_port_t mainPort = MACH_PORT_NULL;
    kern_return_t status = IOMainPort(MACH_PORT_NULL, &mainPort);
    fprintf(stderr, "METAL-MATCH domain=%s pid=%d IOMainPort=%#x nullBootstrap=%s servicesUnavailable=%s\n",
            domain, getpid(), status, getenv("XPC_NULL_BOOTSTRAP") ?: "(unset)",
            getenv("XPC_SERVICES_UNAVAILABLE") ?: "(unset)");
    if (status != KERN_SUCCESS) return;
    IONotificationPortRef port = IONotificationPortCreate(mainPort);
    if (!port) {
        fprintf(stderr, "METAL-MATCH domain=%s notification port unavailable\n", domain);
        return;
    }
    io_iterator_t it = IO_OBJECT_NULL;
    status = IOServiceAddMatchingNotification(
        port, kIOPublishNotification, IOServiceMatching("IOAccelerator"),
        drainUnused, NULL, &it);
    unsigned count = 0;
    bool same = false;
    if (status == KERN_SUCCESS) {
        io_service_t item;
        while ((item = IOIteratorNext(it))) {
            ++count;
            if (IOObjectIsEqualTo(item, target)) same = true;
            IOObjectRelease(item);
        }
        IOObjectRelease(it);
    }
    fprintf(stderr, "METAL-MATCH domain=%s IOServicePublish=%#x count=%u sameAccelerator=%d compatibility=%d\n",
            domain, status, count, same, IOObjectConformsTo(target, "IOServiceCompatibility"));
    io_object_t token = IO_OBJECT_NULL;
    status = IOServiceAddInterestNotification(port, target, kIOGeneralInterest, interest, NULL, &token);
    fprintf(stderr, "METAL-MATCH domain=%s generalInterest=%#x\n", domain, status);
    if (token) IOObjectRelease(token);
    IONotificationPortDestroy(port);

    NSString *name = property(target, CFSTR("MetalPluginName"));
    if (!isMuyuPlugin(name)) return;
    typedef int (*FindBundle)(const char *, char *, size_t);
    FindBundle resolve = (FindBundle)dlsym(RTLD_DEFAULT, "gpu_bundle_find_trusted");
    if (!resolve) {
        fprintf(stderr, "METAL-MATCH domain=%s resolver unavailable: %s\n", domain, dlerror());
        return;
    }
    char path[1024] = {0};
    errno = 0;
    int rc = resolve(name.UTF8String, path, sizeof path);
    int saved = errno;
    fprintf(stderr, "METAL-MATCH domain=%s bundleLookup=%d errno=%d path=%s\n",
            domain, rc, saved, rc == 0 ? path : "(none)");
}

static void imageAdded(const struct mach_header *image, intptr_t slide)
{
    (void)slide;
    Dl_info info;
    if (dladdr(image, &info) && info.dli_fname &&
        (strstr(info.dli_fname, ".bundle/") || strstr(info.dli_fname, "IOGPU.framework")))
        fprintf(stderr, "METAL-PROBE framework loaded=%s\n", info.dli_fname);
}

@protocol AcceleratorPort
- (mach_port_t)acceleratorPort;
@end

static void describeDevices(NSArray<id<MTLDevice>> *devices)
{
    for (id<MTLDevice> device in devices) {
        @try {
            BOOL hasPort = [device respondsToSelector:@selector(acceleratorPort)];
            mach_port_t port = hasPort ? [(id<AcceleratorPort>)device acceleratorPort] : MACH_PORT_NULL;
            fprintf(stderr, "METAL-PROBE device name=%s class=%s registry=%#llx acceleratorPort=%#x hasPort=%d\n",
                    text(device.name), object_getClassName(device),
                    (unsigned long long)device.registryID, port, hasPort);
            fprintf(stderr, "METAL-PROBE device headless=%d lowPower=%d removable=%d "
                    "unified=%d maxBuffer=%llu maxThreadgroupMem=%lu\n",
                    device.headless, device.lowPower, device.removable,
                    device.hasUnifiedMemory,
                    (unsigned long long)device.maxBufferLength,
                    (unsigned long)device.maxThreadgroupMemoryLength);
        } @catch (NSException *e) {
            fprintf(stderr, "METAL-PROBE device exception=%s\n", text(e.description));
        }
    }
}

static int capsProbe(void)
{
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        fprintf(stderr, "METAL-PROBE caps no device\n");
        return 1;
    }
    describeDevices(@[device]);
    fprintf(stderr, "METAL-PROBE caps apple7=%d apple8=%d mac2=%d common3=%d metal3=%d\n",
            [device supportsFamily:MTLGPUFamilyApple7],
            [device supportsFamily:MTLGPUFamilyApple8],
            [device supportsFamily:MTLGPUFamilyMac2],
            [device supportsFamily:MTLGPUFamilyCommon3],
            [device supportsFamily:MTLGPUFamilyMetal3]);
    return 0;
}

static void enumerate(const char *domain)
{
    _dyld_register_func_for_add_image(imageAdded);
    dispatch_semaphore_t added = dispatch_semaphore_create(0);
    id<NSObject> observer = nil;
    fprintf(stderr, "METAL-PROBE framework begin MTLCopyAllDevicesWithObserver\n");
    NSArray *initial = MTLCopyAllDevicesWithObserver(&observer, ^(id<MTLDevice> device, MTLDeviceNotificationName event) {
        (void)device;
        fprintf(stderr, "METAL-PROBE framework notification=%s\n", text(event));
        if ([event isEqual:MTLDeviceWasAddedNotification]) dispatch_semaphore_signal(added);
    });
    fprintf(stderr, "METAL-PROBE framework initial=%lu domain=%s\n", (unsigned long)initial.count, domain);
    NSArray *devices = MTLCopyAllDevices();
    fprintf(stderr, "METAL-PROBE MTLCopyAllDevices count=%lu domain=%s\n", (unsigned long)devices.count, domain);
    if (!initial.count && !devices.count) {
        long timeout = dispatch_semaphore_wait(added, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC));
        devices = MTLCopyAllDevices();
        fprintf(stderr, "METAL-PROBE framework after_wait=%lu timedOut=%d domain=%s\n",
                (unsigned long)devices.count, timeout != 0, domain);
    }
    describeDevices(devices.count ? devices : initial);
    if (observer) MTLRemoveDeviceObserver(observer);
}

static void signing(NSString *path)
{
    SecStaticCodeRef code = NULL;
    CFDictionaryRef info = NULL;
    OSStatus status = SecStaticCodeCreateWithPath(
        (__bridge CFURLRef)[NSURL fileURLWithPath:path], kSecCSDefaultFlags, &code);
    if (status == errSecSuccess)
        status = SecCodeCopySigningInformation(code, kSecCSSigningInformation, &info);
    NSData *hash = ((__bridge NSDictionary *)info)[(__bridge NSString *)kSecCodeInfoUnique];
    NSMutableString *hex = [NSMutableString string];
    const uint8_t *bytes = hash.bytes;
    for (NSUInteger i = 0; i < hash.length; ++i)
        [hex appendFormat:@"%02x", (unsigned)bytes[i]];
    fprintf(stderr, "METAL-PROBE signing path=%s status=%d cdhash=%s\n",
            text(path), (int)status, text(hex));
    if (info) CFRelease(info);
    if (code) CFRelease(code);
}

static void validateInstalledCode(NSString *kind, NSString *path)
{
    SecStaticCodeRef code = NULL;
    CFErrorRef details = NULL;
    OSStatus status = SecStaticCodeCreateWithPath(
        (__bridge CFURLRef)[NSURL fileURLWithPath:path], kSecCSDefaultFlags, &code);
    if (status == errSecSuccess) {
        status = SecStaticCodeCheckValidityWithErrors(
            code, kSecCSStrictValidate | kSecCSCheckNestedCode, NULL, &details);
    }
    NSError *error = CFBridgingRelease(details);
    NSString *message = error.localizedDescription;
    if (!message && status != errSecSuccess)
        message = CFBridgingRelease(SecCopyErrorMessageString(status, NULL));
    fprintf(stderr, "METAL-PACKAGE kind=%s status=%d path=%s detail=%s\n",
            text(kind), (int)status, text(path), text(message ?: @"-"));
    if (code) CFRelease(code);
}

static NSString *shaderCompiler(NSBundle *bundle)
{
    return [bundle pathForResource:@"libAdrenoCompiler" ofType:@"dylib"];
}

static void validateInstalledBundle(io_service_t service)
{
    NSString *name = property(service, CFSTR("MetalPluginName")) ?: @"TurnipMetal";
    NSString *path = [NSString stringWithFormat:@"/System/Library/Extensions/%@.bundle", name];
    fprintf(stderr, "METAL-PACKAGE begin domain=system plugin=%s\n", text(name));
    validateInstalledCode(@"bundle", path);
    NSBundle *bundle = [NSBundle bundleWithPath:path];
    if (bundle.executablePath) {
        validateInstalledCode(@"executable", bundle.executablePath);
        if (shaderCompiler(bundle))
            validateInstalledCode(@"compiler", shaderCompiler(bundle));
    } else {
        fprintf(stderr, "METAL-PACKAGE executable missing from bundle %s\n", text(path));
    }
}

static void load(NSString *path)
{
    fprintf(stderr, "METAL-PROBE dlopen begin path=%s\n", text(path));
    void *handle = dlopen(path.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
    const char *error = handle ? NULL : dlerror();
    fprintf(stderr, "METAL-PROBE dlopen %s path=%s%s%s\n",
            handle ? "ok" : "failed", text(path), handle ? "" : " error=", error ?: "");
}

static void inspect(io_service_t service)
{
    NSString *name = property(service, CFSTR("MetalPluginName"));
    NSString *driver = property(service, CFSTR("MetalPluginClassName"));
    uint64_t registry = 0;
    IORegistryEntryGetRegistryEntryID(service, &registry);
    io_string_t ioPath = {0};
    IORegistryEntryGetPath(service, kIOServicePlane, ioPath);
    fprintf(stderr, "METAL-PROBE accelerator path=%s registry=%#llx IOAccelerator=%d "
            "MetalPluginName=%s MetalPluginClassName=%s\n",
            ioPath, (unsigned long long)registry,
            IOObjectConformsTo(service, "IOAccelerator"), text(name), text(driver));
    if (!isMuyuPlugin(name)) {
        fprintf(stderr, "METAL-PROBE unexpected plugin name, skipping manual load\n");
        return;
    }
    for (NSString *dir in @[@"/System/Library/Extensions", @"/Library/GPUBundles"]) {
        NSString *path = [dir stringByAppendingPathComponent:[name stringByAppendingPathExtension:@"bundle"]];
        struct stat st;
        if (stat(path.fileSystemRepresentation, &st) < 0) {
            fprintf(stderr, "METAL-PROBE candidate path=%s errno=%d (%s)\n",
                    text(path), errno, strerror(errno));
            continue;
        }
        fprintf(stderr, "METAL-PROBE candidate path=%s dir=%d uid=%u mode=%o\n",
                text(path), S_ISDIR(st.st_mode), st.st_uid, st.st_mode & 07777);
        NSBundle *bundle = [NSBundle bundleWithPath:path];
        NSDictionary *info = bundle.infoDictionary;
        fprintf(stderr, "METAL-PROBE Info id=%s type=%s executable=%s principal=%s\n",
                text(bundle.bundleIdentifier), text(info[@"CFBundlePackageType"]),
                text(bundle.executablePath), text(info[@"NSPrincipalClass"]));
        if (!bundle.executablePath) continue;
        load(bundle.executablePath);
        NSError *error = nil;
        BOOL loaded = [bundle loadAndReturnError:&error];
        fprintf(stderr, "METAL-PROBE NSBundle load=%d path=%s error=%s\n",
                loaded, text(path), text(error.userInfo.description));
        Class cls = loaded && driver ? [bundle classNamed:driver] : Nil;
        Class base = NSClassFromString(@"IOGPUMetalDevice");
        Class metalBase = NSClassFromString(@"_MTLDevice");
        fprintf(stderr, "METAL-MATCH bundle _MTLDeviceSubclass=%d\n",
                cls && metalBase && [cls isSubclassOfClass:metalBase]);
        fprintf(stderr, "METAL-PROBE class=%s IOGPUMetalDeviceSubclass=%d "
                "initWithAcceleratorPort=%d classImage=%s\n",
                cls ? class_getName(cls) : "(absent)",
                cls && base && [cls isSubclassOfClass:base],
                cls && [cls instancesRespondToSelector:NSSelectorFromString(@"initWithAcceleratorPort:")],
                cls ? class_getImageName(cls) : "(absent)");
        NSString *compiler = shaderCompiler(bundle);
        if (compiler)
            load(compiler);
        signing(bundle.executablePath);
        if (compiler)
            signing(compiler);
    }
}

static pid_t spawnPhase(const char *program, const char *phase)
{
    char *const args[] = {(char *)program, (char *)phase, NULL};
    pid_t pid = -1;
    int err = posix_spawn(&pid, program, NULL, NULL, args, environ);
    if (err) fprintf(stderr, "METAL-PROBE spawn %s error=%s\n", phase, strerror(err));
    return err ? -1 : pid;
}

static void traceFramework(pid_t pid)
{
    char command[120];
    snprintf(command, sizeof command, "/usr/bin/fs_usage -w -f filesys -t 75 %d", pid);
    FILE *trace = popen(command, "r");
    if (!trace) {
        fprintf(stderr, "METAL-PROBE fs_usage error=%s\n", strerror(errno));
        return;
    }
    char *line = NULL;
    size_t size = 0;
    unsigned matches = 0;
    while (getline(&line, &size, trace) >= 0) {
        if (strstr(line, "/GPUBundles") || strstr(line, "TurnipMetal") ||
            strstr(line, "NativeAdrenoMetal") || strstr(line, "/Library/Extensions/")) {
            if (++matches <= 32) fprintf(stderr, "METAL-PROBE lookup %s", line);
        }
    }
    free(line);
    int status = pclose(trace);
    fprintf(stderr, "METAL-PROBE fs_usage pid=%d matches=%u wait_status=%d\n", pid, matches, status);
}

static int gpuHang(void)
{
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        fprintf(stderr, "METAL-PROBE gpu-hang no device\n");
        return 1;
    }
    NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void spin(device atomic_uint *flag [[buffer(0)]], device uint *out [[buffer(1)]]) {\n"
        "    uint n = 0;\n"
        "    while (atomic_load_explicit(flag, memory_order_relaxed) == 0u) n++;\n"
        "    out[0] = n;\n"
        "}\n"
        "kernel void fill(device uint *out [[buffer(0)]], uint i [[thread_position_in_grid]]) { out[i] = i * 3u + 1u; }\n";
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    id<MTLComputePipelineState> spin = library
        ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"spin"] error:&error]
        : nil;
    id<MTLComputePipelineState> fill = spin
        ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"fill"] error:&error]
        : nil;
    if (!fill) {
        fprintf(stderr, "METAL-PROBE gpu-hang setup error=%s\n", text(error.description));
        return 1;
    }
    enum { Count = 1024 };
    id<MTLBuffer> flag = [device newBufferWithLength:4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = [device newBufferWithLength:Count * 4 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    memset(flag.contents, 0, 4);

    id<MTLCommandBuffer> hung = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [hung computeCommandEncoder];
    [encoder setComputePipelineState:spin];
    [encoder setBuffer:flag offset:0 atIndex:0];
    [encoder setBuffer:out offset:0 atIndex:1];
    [encoder dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder endEncoding];
    const uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    [hung commit];
    [hung waitUntilCompleted];
    fprintf(stderr, "METAL-PROBE gpu-hang hung status=%ld error=%s after %llu ms\n", (long)hung.status,
            text(hung.error.description), (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1000000ull);

    for (int attempt = 1; attempt <= 3; ++attempt) {
        memset(out.contents, 0, Count * 4);
        id<MTLCommandBuffer> after = [queue commandBuffer];
        encoder = [after computeCommandEncoder];
        [encoder setComputePipelineState:fill];
        [encoder setBuffer:out offset:0 atIndex:0];
        [encoder dispatchThreads:MTLSizeMake(Count, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [encoder endEncoding];
        [after commit];
        [after waitUntilCompleted];
        const uint32_t *words = out.contents;
        unsigned good = 0;
        for (unsigned i = 0; i < Count; ++i) good += (words[i] == i * 3u + 1u);
        fprintf(stderr, "METAL-PROBE gpu-hang after attempt=%d status=%ld error=%s good=%u/%u\n",
                attempt, (long)after.status, text(after.error.description), good, (unsigned)Count);
        if (after.status == MTLCommandBufferStatusCompleted && good == Count) return 0;
    }
    return 1;
}

static uint32_t syncSource(uint32_t x, uint32_t y, uint32_t round)
{
    uint32_t v = x * 0x9E3779B1u ^ y * 0x85EBCA77u ^ (round + 1u) * 0xC2B2AE3Du;
    v ^= v >> 15;
    return v * 0x2C1B3C6Du;
}
static uint32_t syncTarget(uint32_t source, uint32_t round) { return source * 0x27D4EB2Fu + round; }

static int surfaceSync(void)
{
    enum { Width = 512, Height = 512, Rounds = 8 };
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        fprintf(stderr, "METAL-PROBE surface-sync no device\n");
        return 1;
    }
    NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void step(texture2d<uint, access::read> src [[texture(0)]], texture2d<uint, access::write> dst [[texture(1)]],\n"
        "                 constant uint &round [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {\n"
        "    dst.write(uint4(src.read(gid).x * 0x27D4EB2Fu + round, 0u, 0u, 0u), gid);\n"
        "}\n";
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    id<MTLComputePipelineState> step = library
        ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"step"] error:&error]
        : nil;
    if (!step) {
        fprintf(stderr, "METAL-PROBE surface-sync setup error=%s\n", text(error.description));
        return 1;
    }
    NSDictionary *properties = @{
        (id)kIOSurfaceWidth: @(Width),
        (id)kIOSurfaceHeight: @(Height),
        (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfaceBytesPerRow: @(Width * 4),
        (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA'),
    };
    IOSurfaceRef surfaces[2] = {
        IOSurfaceCreate((__bridge CFDictionaryRef)properties),
        IOSurfaceCreate((__bridge CFDictionaryRef)properties),
    };
    if (!surfaces[0] || !surfaces[1]) {
        fprintf(stderr, "METAL-PROBE surface-sync IOSurfaceCreate failed\n");
        if (surfaces[0]) CFRelease(surfaces[0]);
        if (surfaces[1]) CFRelease(surfaces[1]);
        return 1;
    }
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                                                                 width:Width
                                                                                height:Height
                                                                             mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> input = [device newTextureWithDescriptor:d iosurface:surfaces[0] plane:0];
    d.usage = MTLTextureUsageShaderWrite;
    id<MTLTexture> output = [device newTextureWithDescriptor:d iosurface:surfaces[1] plane:0];
    if (!input || !output) {
        fprintf(stderr, "METAL-PROBE surface-sync texture over IOSurface refused\n");
        CFRelease(surfaces[0]);
        CFRelease(surfaces[1]);
        return 1;
    }
    id<MTLCommandQueue> queue = [device newCommandQueue];
    const size_t inRow = IOSurfaceGetBytesPerRow(surfaces[0]) / 4;
    const size_t outRow = IOSurfaceGetBytesPerRow(surfaces[1]) / 4;
    unsigned badRounds = 0;
    uint64_t total = 1469598103934665603ull, expected = 1469598103934665603ull;
    for (uint32_t round = 0; round < Rounds; ++round) {
        uint64_t want_hash = 1469598103934665603ull;
        IOSurfaceLock(surfaces[0], 0, NULL);
        uint32_t *in = IOSurfaceGetBaseAddress(surfaces[0]);
        uint32_t sink = 0;
        for (uint32_t y = 0; y < Height; ++y)
            for (uint32_t x = 0; x < Width; ++x) sink += ((volatile const uint32_t *)in)[y * inRow + x];
        for (uint32_t y = 0; y < Height; ++y)
            for (uint32_t x = 0; x < Width; ++x) in[y * inRow + x] = syncSource(x, y, round);
        IOSurfaceUnlock(surfaces[0], 0, NULL);
        (void)sink;

        id<MTLCommandBuffer> command = [queue commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
        [encoder setComputePipelineState:step];
        [encoder setTexture:input atIndex:0];
        [encoder setTexture:output atIndex:1];
        [encoder setBytes:&round length:sizeof round atIndex:0];
        [encoder dispatchThreads:MTLSizeMake(Width, Height, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [encoder endEncoding];
        [command commit];
        [command waitUntilCompleted];

        unsigned staleSource = 0, staleTarget = 0, other = 0;
        uint64_t hash = 1469598103934665603ull;
        IOSurfaceLock(surfaces[1], kIOSurfaceLockReadOnly, NULL);
        const uint32_t *out = IOSurfaceGetBaseAddress(surfaces[1]);
        for (uint32_t y = 0; y < Height; ++y) {
            for (uint32_t x = 0; x < Width; ++x) {
                const uint32_t got = out[y * outRow + x];
                const uint32_t want = syncTarget(syncSource(x, y, round), round);
                hash = (hash ^ got) * 1099511628211ull;
                want_hash = (want_hash ^ want) * 1099511628211ull;
                if (got == want) continue;
                const uint32_t previous = round ? syncSource(x, y, round - 1) : 0;
                if (got == syncTarget(previous, round)) ++staleSource;
                else if (round && got == syncTarget(previous, round - 1)) ++staleTarget;
                else ++other;
            }
        }
        IOSurfaceUnlock(surfaces[1], kIOSurfaceLockReadOnly, NULL);
        total = (total ^ hash) * 1099511628211ull;
        expected = (expected ^ want_hash) * 1099511628211ull;
        const unsigned bad = staleSource + staleTarget + other;
        badRounds += (bad != 0);
        fprintf(stderr, "METAL-PROBE surface-sync round=%u status=%ld words=%u bad=%u "
                "stale-source=%u stale-target=%u other=%u hash=%016llx\n",
                round, (long)command.status, (unsigned)(Width * Height), bad,
                staleSource, staleTarget, other, (unsigned long long)hash);
    }
    fprintf(stderr, "METAL-PROBE surface-sync result=%s bad-rounds=%u/%u hash=%016llx expected=%016llx\n",
            badRounds || total != expected ? "FAIL" : "PASS", badRounds, (unsigned)Rounds,
            (unsigned long long)total, (unsigned long long)expected);
    CFRelease(surfaces[0]);
    CFRelease(surfaces[1]);
    return badRounds || total != expected ? 1 : 0;
}

typedef struct { uint32_t w, h, count, stride, phase, pad[3]; } TgParams;

static float tgStoreValue(uint32_t group, uint32_t thread)
{
    return (float)((group * 131u + thread * 7u + 3u) & 0xFFFFu);
}

static int tgBarrier(void)
{
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        fprintf(stderr, "METAL-PROBE tg-barrier no device\n");
        return 1;
    }
    NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "struct P { uint w, h, count, stride, phase, pad0, pad1, pad2; };\n"
        "kernel void step(device float *out [[buffer(0)]], constant P &p [[buffer(1)]],\n"
        "                 threadgroup float4 *sub [[threadgroup(0)]], ushort idx [[thread_index_in_threadgroup]],\n"
        "                 uint2 tg [[threadgroup_position_in_grid]], uint2 groups [[threadgroups_per_grid]]) {\n"
        "    uint group = tg.y * groups.x + tg.x;\n"
        "    if (idx <= p.count) {\n"
        "        float v = float((group * 131u + uint(idx) * 7u + 3u) & 0xFFFFu);\n"
        "        sub[idx] = float4(v, v + 1.0f, v + 2.0f, v + 3.0f);\n"
        "    }\n"
        "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "    int start = int((uint(idx) * p.stride + p.phase) % (p.count + 1u));\n"
        "    float4 acc = float4(0.0f);\n"
        "    for (int k = 0; k < 4; ++k) acc = fma(sub[clamp(start + k, 0, int(p.count))], float4(float(k + 1)), acc);\n"
        "    out[group * p.w * p.h + uint(idx)] = acc.x + acc.y + acc.z + acc.w;\n"
        "}\n";
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    id<MTLComputePipelineState> step = library
        ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"step"] error:&error]
        : nil;
    if (!step) {
        fprintf(stderr, "METAL-PROBE tg-barrier setup error=%s\n", text(error.description));
        return 1;
    }
    unsigned long long privateLimit = 0;
    @try {
        privateLimit = [[(id)device valueForKey:@"maxComputeThreadgroupMemory"] unsignedLongLongValue];
    } @catch (NSException *e) {
        privateLimit = ~0ull;
    }
    fprintf(stderr, "METAL-PROBE tg-barrier device maxThreadgroupMemoryLength=%lu maxComputeThreadgroupMemory=%llu "
            "pipeline threadExecutionWidth=%lu maxTotalThreadsPerThreadgroup=%lu staticThreadgroupMemoryLength=%lu\n",
            (unsigned long)device.maxThreadgroupMemoryLength, privateLimit,
            (unsigned long)step.threadExecutionWidth,
            (unsigned long)step.maxTotalThreadsPerThreadgroup,
            (unsigned long)step.staticThreadgroupMemoryLength);
    static const uint32_t shapes[][2] = {
        {32, 1}, {64, 1}, {96, 1}, {128, 1}, {256, 1}, {512, 1}, {1024, 1},
        {16, 16}, {32, 8}, {8, 32}, {32, 32},
    };
    enum { GroupsX = 64, GroupsY = 8, Runs = 4 };
    id<MTLCommandQueue> queue = [device newCommandQueue];
    unsigned badCases = 0, cases = 0;
    for (size_t s = 0; s < sizeof shapes / sizeof *shapes; ++s) {
        const uint32_t w = shapes[s][0], h = shapes[s][1], threads = w * h;
        if (threads > step.maxTotalThreadsPerThreadgroup) {
            fprintf(stderr, "METAL-PROBE tg-barrier shape=%ux%u skipped (pipeline limit %lu)\n",
                    w, h, (unsigned long)step.maxTotalThreadsPerThreadgroup);
            continue;
        }
        const uint32_t lengths[2] = {threads * 16u, 32u * 1024u};
        for (int l = 0; l < 2; ++l) {
            if (l && lengths[1] <= lengths[0]) continue;
            TgParams params = {w, h, threads - 1u - (threads >= 64 ? threads / 8u : 0u), 7u, 5u, {0, 0, 0}};
            const NSUInteger words = (NSUInteger)GroupsX * GroupsY * threads;
            id<MTLBuffer> out = [device newBufferWithLength:words * 4 options:MTLResourceStorageModeShared];
            unsigned bad[4] = {0, 0, 0, 0}, total = 0, failedRuns = 0;
            for (int run = 0; run < Runs; ++run) {
                memset(out.contents, 0xff, words * 4);
                id<MTLCommandBuffer> command = [queue commandBuffer];
                id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
                [encoder setComputePipelineState:step];
                [encoder setBuffer:out offset:0 atIndex:0];
                [encoder setBytes:&params length:sizeof params atIndex:1];
                [encoder setThreadgroupMemoryLength:lengths[l] atIndex:0];
                [encoder dispatchThreadgroups:MTLSizeMake(GroupsX, GroupsY, 1)
                        threadsPerThreadgroup:MTLSizeMake(w, h, 1)];
                [encoder endEncoding];
                [command commit];
                [command waitUntilCompleted];
                if (command.status != MTLCommandBufferStatusCompleted) {
                    ++failedRuns;
                    fprintf(stderr, "METAL-PROBE tg-barrier shape=%ux%u length=%u run=%d status=%ld error=%s\n",
                            w, h, lengths[l], run, (long)command.status, text(command.error.description));
                    continue;
                }
                const float *got = out.contents;
                for (uint32_t g = 0; g < GroupsX * GroupsY; ++g) {
                    for (uint32_t t = 0; t < threads; ++t) {
                        const int start = (int)((t * params.stride + params.phase) % (params.count + 1u));
                        float want = 0.0f;
                        int farthest = 0;
                        for (int k = 0; k < 4; ++k) {
                            int slot = start + k;
                            if (slot > (int)params.count) slot = (int)params.count;
                            const float v = tgStoreValue(g, (uint32_t)slot);
                            want += (float)(k + 1) * (4.0f * v + 6.0f);
                            const int d = (slot / 128 != (int)t / 128) ? 3
                                        : (slot / 64 != (int)t / 64) ? 2
                                        : (slot / 32 != (int)t / 32) ? 1 : 0;
                            if (d > farthest) farthest = d;
                        }
                        if (got[g * threads + t] != want) ++bad[farthest];
                    }
                }
            }
            total = bad[0] + bad[1] + bad[2] + bad[3];
            ++cases;
            badCases += (total != 0 || failedRuns != 0);
            fprintf(stderr, "METAL-PROBE tg-barrier shape=%ux%u length=%u runs=%d failed-runs=%u "
                    "bad=%u in32=%u in64=%u in128=%u beyond128=%u\n",
                    w, h, lengths[l], Runs, failedRuns, total, bad[0], bad[1], bad[2], bad[3]);
        }
    }
    fprintf(stderr, "METAL-PROBE tg-barrier result=%s bad-cases=%u/%u\n",
            badCases ? "FAIL" : "PASS", badCases, cases);
    return badCases ? 1 : 0;
}

static uint32_t hazardTexel(uint32_t x, uint32_t y, uint32_t round)
{
    return ((x * 3u + y * 5u + round * 17u) & 255u) |
           (((x ^ y ^ round) & 255u) << 8) |
           (((y * 7u + round) & 255u) << 16) |
           (255u << 24);
}

static int passHazard(void)
{
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        fprintf(stderr, "METAL-PROBE pass-hazard no device\n");
        return 1;
    }
    NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "static float4 pattern(uint2 p, uint r) {\n"
        "    return float4(float((p.x * 3u + p.y * 5u + r * 17u) & 255u), float((p.x ^ p.y ^ r) & 255u),\n"
        "                  float((p.y * 7u + r) & 255u), 255.0f) / 255.0f;\n"
        "}\n"
        "static uint pack(float4 v) { uint4 c = uint4(rint(saturate(v) * 255.0f)); return c.x | c.y << 8 | c.z << 16 | c.w << 24; }\n"
        "kernel void fill(texture2d<float, access::write> t [[texture(0)]], constant uint &r [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {\n"
        "    t.write(pattern(g, r), g);\n"
        "}\n"
        "kernel void fetch(texture2d<float, access::read> t [[texture(0)]], device uint *out [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {\n"
        "    out[g.y * t.get_width() + g.x] = pack(t.read(g));\n"
        "}\n"
        "kernel void take(texture2d<float> t [[texture(0)]], device uint *out [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {\n"
        "    constexpr sampler s(filter::nearest, coord::pixel, address::clamp_to_edge);\n"
        "    out[g.y * t.get_width() + g.x] = pack(t.sample(s, float2(g) + 0.5f, level(0.0f)));\n"
        "}\n"
        "struct V { float4 p [[position]]; };\n"
        "vertex V cover(uint i [[vertex_id]]) { float2 q = float2((i << 1) & 2, i & 2); V v; v.p = float4(q * 2.0f - 1.0f, 0.0f, 1.0f); return v; }\n"
        "fragment float4 paint(V v [[stage_in]], constant uint &r [[buffer(0)]]) { return pattern(uint2(v.p.xy), r); }\n";
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    id<MTLComputePipelineState> fill = library
        ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"fill"] error:&error] : nil;
    id<MTLComputePipelineState> fetch = fill
        ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"fetch"] error:&error] : nil;
    id<MTLComputePipelineState> take = fetch
        ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"take"] error:&error] : nil;
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = [library newFunctionWithName:@"cover"];
    rd.fragmentFunction = [library newFunctionWithName:@"paint"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> paint = take
        ? [device newRenderPipelineStateWithDescriptor:rd error:&error] : nil;
    if (!paint) {
        fprintf(stderr, "METAL-PROBE pass-hazard setup error=%s\n", text(error.description));
        return 1;
    }
    enum { Side = 1024, Rounds = 6 };
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                 width:Side
                                                                                height:Side
                                                                             mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    id<MTLTexture> texture = [device newTextureWithDescriptor:d];
    id<MTLBuffer> out = [device newBufferWithLength:Side * Side * 4 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    static const char *const names[] = {
        "compute-encoder-read", "compute-dispatch-read", "compute-encoder-sample", "render-compute-read",
    };
    unsigned badCases = 0;
    const MTLSize grid = MTLSizeMake(Side, Side, 1), group = MTLSizeMake(16, 16, 1);
    for (int c = 0; c < 4; ++c) {
        unsigned bad = 0, byRow[4] = {0, 0, 0, 0}, failed = 0;
        for (uint32_t round = 0; round < Rounds; ++round) {
            const uint32_t r = round + 1u + (uint32_t)c * 8u;
            id<MTLCommandBuffer> command = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = nil;
            if (c == 3) {
                MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = texture;
                pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> render = [command renderCommandEncoderWithDescriptor:pass];
                [render setRenderPipelineState:paint];
                [render setFragmentBytes:&r length:sizeof r atIndex:0];
                [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [render endEncoding];
            } else {
                encoder = [command computeCommandEncoder];
                [encoder setComputePipelineState:fill];
                [encoder setTexture:texture atIndex:0];
                [encoder setBytes:&r length:sizeof r atIndex:0];
                [encoder dispatchThreads:grid threadsPerThreadgroup:group];
                if (c != 1) {
                    [encoder endEncoding];
                    encoder = nil;
                }
            }
            if (!encoder) encoder = [command computeCommandEncoder];
            [encoder setComputePipelineState:c == 2 ? take : fetch];
            [encoder setTexture:texture atIndex:0];
            [encoder setBuffer:out offset:0 atIndex:0];
            [encoder dispatchThreads:grid threadsPerThreadgroup:group];
            [encoder endEncoding];
            [command commit];
            [command waitUntilCompleted];
            if (command.status != MTLCommandBufferStatusCompleted) {
                ++failed;
                fprintf(stderr, "METAL-PROBE pass-hazard case=%s round=%u status=%ld error=%s\n",
                        names[c], round, (long)command.status, text(command.error.description));
                continue;
            }
            const uint32_t *got = out.contents;
            for (uint32_t y = 0; y < Side; ++y)
                for (uint32_t x = 0; x < Side; ++x)
                    if (got[y * Side + x] != hazardTexel(x, y, r)) {
                        ++bad;
                        ++byRow[y & 3];
                    }
        }
        badCases += (bad != 0 || failed != 0);
        fprintf(stderr, "METAL-PROBE pass-hazard case=%s rounds=%d failed=%u bad=%u row%%4=%u,%u,%u,%u\n",
                names[c], Rounds, failed, bad, byRow[0], byRow[1], byRow[2], byRow[3]);
    }
    fprintf(stderr, "METAL-PROBE pass-hazard result=%s bad-cases=%u/4\n",
            badCases ? "FAIL" : "PASS", badCases);
    return badCases ? 1 : 0;
}

extern int muyu_geometry_probe(int argc, char **argv);
extern int muyu_workloads_probe(int argc, char **argv);
#ifdef MUYU_PROBE_WEB
extern int muyu_web_trial(const char *arg);
#endif
#ifdef MUYU_PROBE_MEDIA
extern int muyu_video_trial(int argc, char **argv);
extern int muyu_camera_pattern(int smoke);
extern int muyu_motion_trial(int argc, const char *argv[]);
#endif
#ifdef MUYU_PROBE_HMX
extern int muyu_dense3_device_probe(const char *module, int smoke);
#endif

int main(int argc, char **argv)
{
    @autoreleasepool {
#ifdef MUYU_PROBE_HMX
        if (argc >= 2 && !strcmp(argv[1], "--dense3-hmx")) {
            if (argc != 3 || (strcmp(argv[2], "--run") && strcmp(argv[2], "--smoke"))) return 2;
            return muyu_dense3_device_probe("./libmuyu_dense3.so", !strcmp(argv[2], "--smoke"));
        }
#endif
#ifdef MUYU_PROBE_MEDIA
        if (argc >= 2 && !strcmp(argv[1], "--camera-pattern")) {
            if (argc != 3 || (strcmp(argv[2], "--run") && strcmp(argv[2], "--smoke"))) return 2;
            return muyu_camera_pattern(!strcmp(argv[2], "--smoke"));
        }
        if (argc >= 2 && !strcmp(argv[1], "--video")) return muyu_video_trial(argc - 1, argv + 1);
        if (argc >= 2 && !strcmp(argv[1], "--motion")) {
            if (argc != 2) return 2;
            const char *args[] = {"motion", "13", NULL};
            return muyu_motion_trial(2,args);
        }
#endif
#ifdef MUYU_PROBE_WEB
        if (argc >= 2 && !strcmp(argv[1], "--web-local")) return argc == 3 ? muyu_web_trial(argv[2]) : 2;
#endif
        if (argc >= 2 && !strcmp(argv[1], "--workloads")) return muyu_workloads_probe(argc-1, argv+1);
        if (argc >= 2 && !strcmp(argv[1], "--geometry")) return muyu_geometry_probe(argc-1, argv+1);
        if (argc == 2 && (!strcmp(argv[1], "caps") || !strcmp(argv[1], "--caps"))) return capsProbe();
        if (argc == 2 && !strcmp(argv[1], "gpu-hang")) return gpuHang();
        if (argc == 2 && !strcmp(argv[1], "surface-sync")) return surfaceSync();
        if (argc == 2 && !strcmp(argv[1], "tg-barrier")) return tgBarrier();
        if (argc == 2 && !strcmp(argv[1], "pass-hazard")) return passHazard();
        if (argc == 1) {
            fprintf(stderr, "METAL-PROBE start uid=%u\n", geteuid());
            pid_t framework = spawnPhase(argv[0], "framework");
            pid_t bundle = spawnPhase(argv[0], "bundle");
            if (framework > 0) traceFramework(framework);
            for (int i = 0; i < 2; ++i) {
                pid_t child = i ? bundle : framework;
                int status;
                if (child > 0 && waitpid(child, &status, 0) == child)
                    fprintf(stderr, "METAL-PROBE %s exit=%d signal=%d\n", i ? "bundle" : "framework",
                            WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                            WIFSIGNALED(status) ? WTERMSIG(status) : 0);
            }
            return 0;
        }
        if (argc == 2 && (!strcmp(argv[1], "enumerate-ready") || !strcmp(argv[1], "system-enumerate"))) {
            @try {
                enumerate(!strcmp(argv[1], "system-enumerate") ? "system" : "rc");
            } @catch (NSException *e) {
                fprintf(stderr, "METAL-PROBE framework exception=%s\n", text(e.description));
                return 1;
            }
            return 0;
        }
        if (argc != 2 || (strcmp(argv[1], "framework") && strcmp(argv[1], "bundle") && strcmp(argv[1], "system")))
            return 2;
        io_service_t service = accelerator(argv[1]);
        if (!service) return 1;
        @try {
            BOOL system = !strcmp(argv[1], "system");
            if (system) {
                checkDiscovery(service, "system");
                validateInstalledBundle(service);
            }
            if (system || !strcmp(argv[1], "framework")) {
                fprintf(stderr, "METAL-PROBE framework accelerator published, starting clean enumeration\n");
                execl(argv[0], argv[0], system ? "system-enumerate" : "enumerate-ready", (char *)NULL);
                perror("METAL-PROBE exec framework");
                IOObjectRelease(service);
                return 1;
            }
            reportRegistry(service);
            checkDiscovery(service, "rc");
            inspect(service);
        } @catch (NSException *e) {
            fprintf(stderr, "METAL-PROBE %s exception=%s\n", argv[1], text(e.description));
            IOObjectRelease(service);
            return 1;
        }
        IOObjectRelease(service);
        return 0;
    }
}
