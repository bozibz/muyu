/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Load and validate a signed PianoMicNS.driver bundle from an arm64e host process
 * mirroring coreaudiod's driver helper: signature validity, CFBundle load,
 * CFPlugIn factory lookup, QueryInterface (including null-out safety), Initialize,
 * plug-in/device/stream properties, and StartIO refusal when piano-mic-tap is absent.
 * With --refused, asserts that an arm64 control bundle is rejected with "need 'arm64e'".
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <dlfcn.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned g_checks;
#define EXPECT(expr)                                                               \
    do {                                                                           \
        ++g_checks;                                                                \
        if (!(expr)) {                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);        \
            exit(1);                                                               \
        }                                                                          \
    } while (0)

static OSStatus noop_changed(AudioServerPlugInHostRef h, AudioObjectID o, UInt32 n,
                             const AudioObjectPropertyAddress *a)
{ (void)h; (void)o; (void)n; (void)a; return 0; }
static OSStatus noop_copy(AudioServerPlugInHostRef h, CFStringRef k, CFPropertyListRef *d)
{ (void)h; (void)k; *d = NULL; return 0; }
static OSStatus noop_write(AudioServerPlugInHostRef h, CFStringRef k, CFPropertyListRef d)
{ (void)h; (void)k; (void)d; return 0; }
static OSStatus noop_del(AudioServerPlugInHostRef h, CFStringRef k)
{ (void)h; (void)k; return 0; }
static OSStatus noop_cfg(AudioServerPlugInHostRef h, AudioObjectID o, UInt64 a, void *i)
{ (void)h; (void)o; (void)a; (void)i; return 0; }

static const AudioServerPlugInHostInterface kTestHost = {
    noop_changed, noop_copy, noop_write, noop_del, noop_cfg
};

static AudioServerPlugInDriverRef g_drv;

static OSStatus get_prop(AudioObjectID obj, AudioObjectPropertySelector sel,
                         AudioObjectPropertyScope scope, void *out, UInt32 cap,
                         UInt32 *size, const void *q, UInt32 qsize)
{
    const AudioObjectPropertyAddress addr = {sel, scope, kAudioObjectPropertyElementMain};
    return (*g_drv)->GetPropertyData(g_drv, obj, 0, &addr, qsize, q, cap, size, out);
}

static UInt32 get_u32(AudioObjectID obj, AudioObjectPropertySelector sel,
                      AudioObjectPropertyScope scope)
{
    UInt32 val = 0u, got = 0u;
    EXPECT(get_prop(obj, sel, scope, &val, sizeof(val), &got, NULL, 0u) == 0);
    EXPECT(got == sizeof(val));
    return val;
}

static int prop_str_eq(AudioObjectID obj, AudioObjectPropertySelector sel, const char *want)
{
    CFStringRef s = NULL;
    UInt32 got = 0u;
    if (get_prop(obj, sel, kAudioObjectPropertyScopeGlobal, &s, sizeof(s), &got, NULL, 0u) || !s)
        return 0;
    char buf[256];
    return CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8) && strcmp(buf, want) == 0;
}

#if __has_feature(ptrauth_calls)
static const char kAbi[] = "arm64e";
#else
static const char kAbi[] = "arm64";
#endif

int main(int argc, char **argv)
{
    const int expect_refused = (argc == 3 && strcmp(argv[1], "--refused") == 0);
    if (argc != 2 && !expect_refused) {
        fprintf(stderr, "usage: plugin_host [--refused] BUNDLE\n");
        return 2;
    }
    const char *path = argv[argc - 1];
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(
        NULL, (const UInt8 *)path, (CFIndex)strlen(path), true);
    EXPECT(url != NULL);

    SecStaticCodeRef code = NULL;
    EXPECT(SecStaticCodeCreateWithPath(url, kSecCSDefaultFlags, &code) == errSecSuccess);
    EXPECT(SecStaticCodeCheckValidity(code, kSecCSDefaultFlags, NULL) == errSecSuccess);
    CFRelease(code);

    CFPlugInRef plugin = CFPlugInCreate(NULL, url);
    EXPECT(plugin != NULL);
    CFBundleRef bundle = CFPlugInGetBundle(plugin);
    CFErrorRef err = NULL;
    const Boolean ok = CFBundleLoadExecutableAndReturnError(bundle, &err);
    if (err) CFRelease(err);

    if (expect_refused) {
        EXPECT(!ok);
        CFURLRef exe = CFBundleCopyExecutableURL(bundle);
        char exe_path[PATH_MAX];
        EXPECT(exe && CFURLGetFileSystemRepresentation(exe, true, (UInt8 *)exe_path, sizeof(exe_path)));
        CFRelease(exe);
        void *h = dlopen(exe_path, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        const char *msg = h ? "loaded" : dlerror();
        EXPECT(!h && msg && strstr(msg, "need 'arm64e'") != NULL);
        printf("PASS plugin refused: host %s rejected non-arm64e slice\n", kAbi);
        CFRelease(plugin);
        CFRelease(url);
        return 0;
    }

    EXPECT(ok);
    CFDictionaryRef info = CFBundleGetInfoDictionary(bundle);
    CFArrayRef ucs = CFDictionaryGetValue(info, CFSTR("AudioServerPlugIn_IOKitUserClients"));
    EXPECT(ucs && CFArrayGetCount(ucs) == 1 &&
           CFEqual(CFArrayGetValueAtIndex(ucs, 0), CFSTR("PianoMicTapUserClient")));

    CFArrayRef factories = CFPlugInFindFactoriesForPlugInTypeInPlugIn(kAudioServerPlugInTypeUUID, plugin);
    EXPECT(factories && CFArrayGetCount(factories) == 1);
    void *raw = CFPlugInInstanceCreate(NULL, CFArrayGetValueAtIndex(factories, 0),
                                       kAudioServerPlugInTypeUUID);
    EXPECT(raw != NULL);
    IUnknownVTbl **unk = raw;
    EXPECT((*unk)->QueryInterface(unk, CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID), NULL) == E_POINTER);
    void *iface = NULL;
    EXPECT((*unk)->QueryInterface(unk, CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID), &iface) == S_OK);
    EXPECT(iface != NULL);
    g_drv = iface;

    const AudioServerPlugInHostInterface *host = &kTestHost;
    EXPECT((*g_drv)->Initialize(g_drv, (AudioServerPlugInHostRef)host) == 0);

    AudioObjectID list[4] = {0};
    UInt32 got = 0u;
    EXPECT(get_prop(kAudioObjectPlugInObject, kAudioPlugInPropertyDeviceList,
                    kAudioObjectPropertyScopeGlobal, list, sizeof(list), &got, NULL, 0u) == 0);
    EXPECT(got == sizeof(AudioObjectID) && list[0] == 2u);
    CFStringRef uid = CFSTR("PianoMicNS");
    AudioObjectID dev = 0u;
    EXPECT(get_prop(kAudioObjectPlugInObject, kAudioPlugInPropertyTranslateUIDToDevice,
                    kAudioObjectPropertyScopeGlobal, &dev, sizeof(dev), &got, &uid, sizeof(uid)) == 0);
    EXPECT(dev == 2u);

    EXPECT(prop_str_eq(2u, kAudioObjectPropertyName, "Mic (noise reduced)"));
    EXPECT(prop_str_eq(2u, kAudioDevicePropertyDeviceUID, "PianoMicNS"));
    EXPECT(get_u32(2u, kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal) ==
           kAudioDeviceTransportTypeVirtual);
    EXPECT(get_u32(2u, kAudioDevicePropertyDeviceCanBeDefaultDevice, kAudioObjectPropertyScopeInput) == 1u);
    EXPECT(get_u32(2u, kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, kAudioObjectPropertyScopeGlobal) == 0u);
    EXPECT(get_u32(2u, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput) == 3360u);
    EXPECT(get_u32(2u, kAudioDevicePropertyZeroTimeStampPeriod, kAudioObjectPropertyScopeGlobal) == 16384u);
    EXPECT(get_u32(2u, kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal) == 0u);

    Float64 rate = 0.0;
    EXPECT(get_prop(2u, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal,
                    &rate, sizeof(rate), &got, NULL, 0u) == 0 && rate == 48000.0);
    EXPECT(get_prop(2u, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput,
                    list, sizeof(list), &got, NULL, 0u) == 0 &&
           got == sizeof(AudioObjectID) && list[0] == 3u);
    EXPECT(get_prop(2u, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput,
                    list, sizeof(list), &got, NULL, 0u) == 0 && got == 0u);
    EXPECT(get_prop(2u, kAudioObjectPropertyControlList, kAudioObjectPropertyScopeGlobal,
                    list, sizeof(list), &got, NULL, 0u) == 0 && got == 0u);

    const AudioObjectPropertyAddress bad_addr = {'zzzz', kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    EXPECT(!(*g_drv)->HasProperty(g_drv, 2u, 0, &bad_addr));

    EXPECT(get_u32(3u, kAudioStreamPropertyDirection, kAudioObjectPropertyScopeGlobal) == 1u);
    EXPECT(get_u32(3u, kAudioStreamPropertyTerminalType, kAudioObjectPropertyScopeGlobal) ==
           kAudioStreamTerminalTypeMicrophone);
    AudioStreamBasicDescription fmt;
    EXPECT(get_prop(3u, kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal,
                    &fmt, sizeof(fmt), &got, NULL, 0u) == 0);
    EXPECT(fmt.mSampleRate == 48000.0 && fmt.mChannelsPerFrame == 1u &&
           fmt.mBitsPerChannel == 32u && (fmt.mFormatFlags & kAudioFormatFlagIsFloat));

    const AudioObjectPropertyAddress fmt_addr = {
        kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
    };
    Boolean settable = false;
    EXPECT((*g_drv)->IsPropertySettable(g_drv, 3u, 0, &fmt_addr, &settable) == 0 && settable);
    EXPECT((*g_drv)->SetPropertyData(g_drv, 3u, 0, &fmt_addr, 0u, NULL, sizeof(fmt), &fmt) == 0);
    fmt.mChannelsPerFrame = 2u;
    EXPECT((*g_drv)->SetPropertyData(g_drv, 3u, 0, &fmt_addr, 0u, NULL, sizeof(fmt), &fmt) ==
           kAudioDeviceUnsupportedFormatError);
    fmt.mChannelsPerFrame = 1u;
    fmt.mSampleRate = NAN;
    EXPECT((*g_drv)->SetPropertyData(g_drv, 3u, 0, &fmt_addr, 0u, NULL, sizeof(fmt), &fmt) ==
           kAudioDeviceUnsupportedFormatError);

    Boolean will = false, inplace = false;
    EXPECT((*g_drv)->WillDoIOOperation(g_drv, 2u, 0u, kAudioServerPlugInIOOperationReadInput,
                                       &will, &inplace) == 0 && will && inplace);
    EXPECT((*g_drv)->WillDoIOOperation(g_drv, 2u, 0u, kAudioServerPlugInIOOperationWriteMix,
                                       &will, &inplace) == 0 && !will);
    EXPECT((*g_drv)->StartIO(g_drv, 2u, 1u) == kAudioHardwareNotRunningError);
    EXPECT(get_u32(2u, kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal) == 0u);

    printf("PASS plugin: %u checks in %s host\n", g_checks, kAbi);
    (*g_drv)->Release(g_drv);
    (*unk)->Release(unk);
    CFRelease(factories);
    CFRelease(plugin);
    CFRelease(url);
    return 0;
}
