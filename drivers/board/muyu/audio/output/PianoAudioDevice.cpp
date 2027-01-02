// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// piano's speaker and microphone as the built-in audio devices macOS's HAL takes:
// IOAudio2Devices (HALS_IOA2Manager in audiomxd / coreaudiod matches
// IOServiceMatching("IOAudio2Device") + IOObjectConformsTo), opened through an IOAudio2DeviceUserClient.
// Everything above is stock: the HAL's HALS_IOA2Device/Engine, VirtualAudio (routes, ports, volume).
// The IOAudio2Device top half of the VM-era audio kext (provenance: UPSTREAM), its virtio-snd
// transport replaced by AudioPcm.h's interface: the null transport at levels 3-7 (the devices run
// on their own clock into silence), the DSP's from level 8 (AudioDsp.cpp, AudioLive.h: the Speaker's
// periods to the speakers, the Mic's from the DMICs at level 10; the devices' clock stays the
// host's). The ABI notes below come with it.
//
// VirtualAudio's DeviceFactory picks the physical-device class by the device UID string, with a
// single-transducer class per kind. Two devices: UID "Speaker" (a routable speaker output port) and
// UID "Mic" (a routable built-in-mic input port); the default VirtualAudio device aggregates the two
// as a duplex route.
//
// The original IOAudio2Family is in the kernel collection (a dependency of IOAVFamily), so its two
// class names are taken and its subclass contract is closed. These classes have their own names and
// implement the whole user-client ABI themselves; at attach their metaclasses are linked under the
// family's (PianoAudioDevice -> IOAudio2Device, PianoAudioUserClient -> IOAudio2DeviceUserClient),
// which is what IOService matching and IOObjectConformsTo test. No family code runs on these objects.
// The family's classes derive directly from IOService and IOUserClient (checked in the KC base by
// tooling/k27/check-audio2-family.py), the C++ bases used here.
//
// The ABI, as the source read it off 21H461's AudioServerDriverTransports_IOA2
// (ASDT::IOA2UserClient) and CoreAudio (HALS_IOA2UCDevice):
//   registry   the description, as dictionary keys with spaces ("device UID", "output streams"/"input streams", ...); sample rates
//              are Fixed64 (32.32) SInt64 numbers
//   open       IOServiceOpen type 0; IOConnectSetNotificationPort type 0 (IOAudio2Notification)
//   memory     type 0: the IOAudio2EngineStatus (>= 0x28 bytes: +0 zero sample time, +8 its host time, +0x10 seed; read twice until
//              equal; +0x20 the HAL's write end). type 0x10000000 + stream ID: the stream's ring buffer
//   selectors  0 StartIO, 1 StopIO, 2 SetControlValue, 3 PerformConfigChange,
//              4 SetNominalSampleRate(Fixed64), 5 SetStreamCurrentFormat (id + 40-byte ASBD),
//              6 SetStreamActive, 10 StartIOWithFlags, 11 StopIOWithFlags, 12 SetClientDescription;
//              the HAL also writes "exclusive access owner" (hog mode) through setProperties.
//   I/O        no trap: the HAL reads/writes the ring at the zero-timestamp position. The per-device
//              engine moves one period at a time between its ring and the transport: the speaker
//              device plays, the mic device captures.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/OSKextLib.h>
#include <kern/clock.h>
#include <kern/ipc_mig.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include "AudioPcm.h"
#include "ErhaiAudioFrontend.h"
#include "OutputVolume.h"
#include "AudioControl.h"
#include "AudioControlNotification.h"
#include "AudioCapture.h"
#include "AudioDataSource.h"
#include "AudioDeviceControls.h"
#include "AudioDriverHost.h"
#include "AudioLevelDictionary.h"
#include "AudioTiming.h"
#include "PacedClock.h"
#include "AudioPower.h"

extern "C" {
// Post-mortem and the summary line: the engines' state and their counters.
volatile uint32_t piano_audio_dev_out_running, piano_audio_dev_in_running, piano_audio_dev_clients;
volatile uint64_t piano_audio_dev_periods, piano_audio_dev_late, piano_audio_dev_played, piano_audio_dev_captured;
volatile uint64_t piano_audio_dev_last_selector, piano_audio_dev_selectors, piano_audio_dev_bad_selectors, piano_audio_dev_maps;
volatile int piano_audio_dev_family_status = -1, piano_audio_dev_hog_owner = -1, piano_audio_dev_stage = 0;
}

SYSCTL_DECL(_machdep);

namespace {
volatile uint32_t gTimingMode = PIANO_AUDIO_TIMING_LEGACY;
struct sysctl_oid gTimingModeOid;
bool gTimingModeRegistered;

static int pianoAudioTimingSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int value = int(__atomic_load_n(&gTimingMode, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value != int(PIANO_AUDIO_TIMING_LEGACY) && value != int(PIANO_AUDIO_TIMING_NEW)) return EINVAL;
    __atomic_store_n(&gTimingMode, uint32_t(value), __ATOMIC_RELEASE);
    IOLog("PianoAudio: machdep.piano_audio_timing=%d (%s; read at next StartIO)\n", value,
          value ? "10 ms batching" : "legacy");
    return 0;
}

static void registerPianoAudioTimingSysctl()
{
    if (gTimingModeRegistered) return;
    bzero(&gTimingModeOid, sizeof gTimingModeOid);
    gTimingModeOid.oid_parent = &sysctl__machdep_children;
    gTimingModeOid.oid_number = OID_AUTO;
    gTimingModeOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gTimingModeOid.oid_name = "piano_audio_timing";
    gTimingModeOid.oid_handler = pianoAudioTimingSysctl;
    gTimingModeOid.oid_fmt = "I";
    gTimingModeOid.oid_descr = "PianoAudio batching at next StartIO: 0 = 5 ms, 1 = 10 ms; fixed 7680-frame ring";
    gTimingModeOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gTimingModeOid);
    gTimingModeRegistered = true;
}

using TimingProfile = PianoAudioTiming;
static const TimingProfile &timingProfile(uint32_t mode)
{
    return *piano_audio_timing_profile(mode);
}
static uint32_t selectedTimingMode()
{
    const uint32_t mode = __atomic_load_n(&gTimingMode, __ATOMIC_ACQUIRE);
    return mode == PIANO_AUDIO_TIMING_NEW ? PIANO_AUDIO_TIMING_NEW : PIANO_AUDIO_TIMING_LEGACY;
}

enum : uint32_t {
    Rate = PIANO_AUDIO_RATE,
    OutputChannels = 2, InputChannels = erhai_frontend::inputChannels, StreamID = 1,
    TransportBuiltIn = 0x626c746e,                        // 'bltn'
    FormatLinearPCM = 0x6c70636d,                         // 'lpcm'
    FlagsS16 = 0x4 | 0x8,                                 // signed integer, packed (little endian)
    TerminalSpeaker = 0x73706b72, TerminalMicrophone = 0x6d696372,   // 'spkr', 'micr'
    StatusType = 0, StreamMemory = 0x10000000,
    ControlVolume = 1, ControlMute = 2, ControlVolumeLeft = 3, ControlVolumeRight = 4, ControlDataSource = 5,
    LevelBaseClass = PIANO_AUDIO_CONTROL_BASE_LEVEL,
    LevelClass = PIANO_AUDIO_CONTROL_CLASS_VOLUME,
    MuteBaseClass = PIANO_AUDIO_CONTROL_BASE_TOGGLE,
    MuteClass = PIANO_AUDIO_CONTROL_CLASS_MUTE,
    OutputScope = PIANO_AUDIO_CONTROL_SCOPE_OUTPUT,
};
struct EngineStatus { volatile uint64_t sampleTime, hostTime, seed, reserved, writeEnd; };
static_assert(sizeof(EngineStatus) >= 0x28, "the HAL refuses a smaller engine status");
static_assert(PIANO_AUDIO_RING_FRAMES % PIANO_AUDIO_PERIOD_FRAMES == 0, "both batching modes divide the ring");
constexpr int64_t fixed64(uint32_t hz) { return int64_t(hz) << 32; }
// Wired kernel memory a client maps: the engine status and the ring.
const IOOptionBits Shared = IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared);

// The two devices share one transport, which starts/stops each direction independently:
// a combined view so either device starting or stopping tells the transport the right {output, input} pair.
const PianoPcmTransport *gTransport;
IOLock *gTransportLock;
bool gOutRunning, gInRunning;
void transportSet(bool output, bool running, const PianoOutputSink *sink = nullptr) {
    if (!gTransportLock) return;
    IOLockLock(gTransportLock);
    // Serialize the new binding and the rising edge against changes to the
    // microphone. The transport copies this sink before bind_output returns.
    if (sink && output && running && gTransport && gTransport->bind_output)
        gTransport->bind_output(gTransport->context, sink);
    if (output) gOutRunning = running; else gInRunning = running;
    piano_audio_dev_out_running = gOutRunning; piano_audio_dev_in_running = gInRunning;
    if (gTransport && gTransport->running) gTransport->running(gTransport->context, gOutRunning, gInRunning);
    IOLockUnlock(gTransportLock);
}
}  // namespace

class PianoAudioDevice : public IOService {
    OSDeclareDefaultStructors(PianoAudioDevice)
    typedef IOService super;
public:
    bool isInput;
    const char *uid;
    IOBufferMemoryDescriptor *statusMemory, *ring;
    IOLock *lock;
    thread_t engine;
    bool running, stopping, powerParked, reanchor;
    bool transportBusy = false;
    // Serialize start/stop while allowing synchronous outputReady/outputStopped
    // callbacks to take the device lock inside the transport.
    void changeTransport(bool on) {
        transportBusy = true;
        if (pacedOutput && !on) outputSession.end();
        const PianoOutputSink sink = {outputSession.context(), outputReadyThunk, outputStoppedThunk, outputPullThunk};
        IOLockUnlock(lock);
        transportSet(!isInput, on, pacedOutput && on ? &sink : nullptr);
        IOLockLock(lock);
        transportBusy = false;
        IOLockWakeup(lock, &transportBusy, false);
    }
    bool pacedOutput = false, starting = false, startCancel = false;
    int startResult = 0;
    uint64_t startTime;
    uint64_t pacedDone = 0, pacedPeriods = 0, pacedSoundPeriods = 0;
    uint64_t wrapPeriodTicks = 0, maxStepTicks = 0;
    muyuaudio::PacedClock outputClock{};
    muyuaudio::PacedSession outputSession{};
    uint32_t seed;
    int32_t hogOwner = -1;
    uint32_t timingMode = PIANO_AUDIO_TIMING_LEGACY;
    uint32_t volumePercent = 100, volumeLeftPercent = 100, volumeRightPercent = 100;
    bool masterMute = false;
    int16_t period[PIANO_AUDIO_PERIOD_FRAMES * (InputChannels > OutputChannels ? InputChannels : OutputChannels)];   // run()'s

    bool initRole(bool input, const char *deviceUID);
    void free() override;
    bool start(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
    EngineStatus *status() { return static_cast<EngineStatus *>(statusMemory->getBytesNoCopy()); }
    uint32_t channels() const { return isInput ? InputChannels : OutputChannels; }
    IOMemoryDescriptor *memory(uint32_t type);
    IOReturn startIO();
    IOReturn stopIO();
    void publish(IORegistryEntry *entry);
    OSArray *controls(uint32_t vol, uint32_t volLeft, uint32_t volRight, bool muted) const;
    IOReturn setProperties(OSObject *properties) override;
    IOReturn apply(OSObject *properties, IORegistryEntry *client);
    static void outputReadyThunk(void *cookie, uint64_t hostTime);
    static void outputStoppedThunk(void *cookie, int failed);
    static uint32_t outputPullThunk(void *cookie, int16_t *stereo, uint32_t count, uint64_t hostTime);
    void outputReady(void *cookie, uint64_t anchorHostTime);
    void outputStopped(void *cookie, int failed);
    uint32_t pullOutput(void *cookie, int16_t *stereo, uint32_t count, uint64_t hostTime);
    static void engineMain(void *, wait_result_t);
    void run();
};

namespace {
// publishDevice retains the single built-in speaker for the lifetime of
// the transport. Publish it before registerService can expose StartIO.
// This pointer never comes from a callback's opaque context.
PianoAudioDevice *gPacedSpeaker;
PianoAudioDevice *gPowerDevices[2];
int gDeviceSleep;
}

extern "C" int piano_audio_devices_power(int sleep)
{
    if (sleep) __atomic_store_n(&gDeviceSleep,1,__ATOMIC_RELEASE);
    for (unsigned i=0;i<2;++i) {
        auto *d=__atomic_load_n(&gPowerDevices[i],__ATOMIC_ACQUIRE);
        if (!d) continue;
        IOLockLock(d->lock);
        if (sleep && d->starting) IOLockWakeup(d->lock,&d->startResult,false);
        uint64_t deadline; clock_interval_to_deadline(250,kMillisecondScale,&deadline);
        while (sleep && d->running && !d->pacedOutput && !d->powerParked) {
            if (IOLockSleepDeadline(d->lock,&d->powerParked,deadline,THREAD_UNINT)==THREAD_TIMED_OUT) {
                if (d->running && !d->powerParked) {IOLockUnlock(d->lock); return -1;}
                break;
            }
        }
        if (!sleep) {
            bzero(d->ring->getBytesNoCopy(),PIANO_AUDIO_RING_FRAMES*2u*d->channels());
            d->startTime=mach_absolute_time();
            auto *s=d->status();
            s->sampleTime=0; s->hostTime=d->startTime; s->writeEnd=0;
            __asm__ volatile("dmb ish" ::: "memory");
            s->seed=++d->seed;
            d->reanchor=true;
            IOLockWakeup(d->lock,&gDeviceSleep,false);
            IOLog("PianoAudio: sleep-contract1: HAL reanchor %s seed %u intent %u\n",d->uid,d->seed,d->running?1:0);
        }
        IOLockUnlock(d->lock);
    }
    if (!sleep) {
        __atomic_store_n(&gDeviceSleep,0,__ATOMIC_RELEASE);
        for (unsigned i=0;i<2;++i) {
            auto *d=__atomic_load_n(&gPowerDevices[i],__ATOMIC_ACQUIRE);
            if (!d) continue;
            IOLockLock(d->lock); IOLockWakeup(d->lock,&gDeviceSleep,false); IOLockUnlock(d->lock);
        }
    }
    return 0;
}

class PianoAudioUserClient : public IOUserClient {
    OSDeclareDefaultStructors(PianoAudioUserClient)
    typedef IOUserClient super;
    PianoAudioDevice *device;
    bool startedIO;
    IOLock *notifyLock = nullptr;
    mach_port_t notificationPort = MACH_PORT_NULL;
    io_user_reference_t notificationRefCon = 0;
    unsigned notifyInFlight = 0;
public:
    bool start(IOService *provider) override;
    void free() override;
    IOReturn clientClose() override;
    void stop(IOService *provider) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
    IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) override;
    IOReturn setProperties(OSObject *properties) override;
    uint32_t controlLogCount = 0;
    mach_msg_return_t sendControlNotification(uint32_t controlID, uint32_t applied);
};

OSDefineMetaClassAndStructors(PianoAudioDevice, IOService)
OSDefineMetaClassAndStructors(PianoAudioUserClient, IOUserClient)

namespace {
bool setNumber(OSDictionary *d, const char *key, uint64_t value, unsigned bits = 32) {
    OSNumber *n = OSNumber::withNumber(value, bits);
    const bool ok = n && d->setObject(key, n);
    if (n) n->release();
    return ok;
}
void setNumber(IORegistryEntry *e, const char *key, uint64_t value, unsigned bits = 32) {
    if (OSNumber *n = OSNumber::withNumber(value, bits)) { e->setProperty(key, n); n->release(); }
}
void setBool(OSDictionary *d, const char *key, bool value) { d->setObject(key, value ? kOSBooleanTrue : kOSBooleanFalse); }
OSDictionary *format(uint32_t channels) {
    OSDictionary *f = OSDictionary::withCapacity(8);
    if (!f) return nullptr;
    setNumber(f, "sample rate", uint64_t(fixed64(Rate)), 64);
    setNumber(f, "format ID", FormatLinearPCM);
    setNumber(f, "format flags", FlagsS16);
    setNumber(f, "bytes per packet", 2 * channels);
    setNumber(f, "frames per packet", 1);
    setNumber(f, "bytes per frame", 2 * channels);
    setNumber(f, "channels per frame", channels);
    setNumber(f, "bits per channel", 16);
    return f;
}
OSArray *streams(uint32_t id, uint32_t channels, uint32_t terminal) {
    OSDictionary *stream = OSDictionary::withCapacity(8), *current = format(channels), *range = format(channels);
    OSArray *available = OSArray::withCapacity(1), *list = OSArray::withCapacity(1);
    if (stream && current && range && available && list) {
        setNumber(range, "min sample rate", uint64_t(fixed64(Rate)), 64);
        setNumber(range, "max sample rate", uint64_t(fixed64(Rate)), 64);
        available->setObject(range);
        setNumber(stream, "stream ID", id);
        setNumber(stream, "starting channel", 1);
        setNumber(stream, "latency", 0);
        setNumber(stream, "terminal type", terminal);
        stream->setObject("current format", current);
        stream->setObject("available formats", available);
        list->setObject(stream);
    }
    OSSafeReleaseNULL(stream); OSSafeReleaseNULL(current); OSSafeReleaseNULL(range); OSSafeReleaseNULL(available);
    return list;
}
OSArray *controlSelectors() {
    OSArray *a = OSArray::withCapacity(2);
    if (!a) return nullptr;
    if (OSNumber *n = OSNumber::withNumber(0x6376616c, 32)) { a->setObject(n); n->release(); } // 'cval'
    if (OSNumber *n = OSNumber::withNumber(0x63726e67, 32)) { a->setObject(n); n->release(); } // 'crng'
    return a;
}
OSDictionary *makeControl(uint32_t id, uint32_t baseClass, uint32_t cls, uint32_t value, bool mute, bool input,
                          uint32_t element = PIANO_AUDIO_CONTROL_ELEMENT_MAIN) {
    OSDictionary *d = OSDictionary::withCapacity(32);
    if (!d) return nullptr;
    setNumber(d, "control ID", id);
    setNumber(d, "UsageCase", mute ? 2 : 1);
    setNumber(d, "SampleRate", uint64_t(fixed64(Rate)), 64);
    setNumber(d, "IOAudioEngineDescription", 0);
    setNumber(d, "base class", baseClass);
    setNumber(d, "class", cls);
    setNumber(d, "scope", piano_audio_control_scope(input));
    setNumber(d, "element", element);
    setBool(d, "read only", false);
    setNumber(d, "value", value);
    if (OSArray *a = controlSelectors()) { d->setObject("property selectors", a); a->release(); }
    if (mute) {
        setNumber(d, "minimum value", 0);
        setNumber(d, "maximum value", 1);
        setNumber(d, "integer steps", 1);
        setNumber(d, "left value", value);
        setNumber(d, "center value", value);
        setNumber(d, "right value", value);
        setNumber(d, "left channel", 1);
        setNumber(d, "right channel", input ? InputChannels : OutputChannels);
    } else {
        const auto setNum = [](OSDictionary *dict, const char *key, uint64_t v, unsigned bits) { setNumber(dict, key, v, bits); };
        const uint32_t chCount = element == PIANO_AUDIO_CONTROL_ELEMENT_MAIN ? (input ? InputChannels : OutputChannels) : 1u;
        const bool ok = input
            ? piano_audio_level_dictionary<OSDictionary, OSArray>(d, value, setNum, chCount)
            : erhai_output_level_dictionary<OSDictionary, OSArray>(d, value, setNum, chCount);
        if (!ok) {
            d->release();
            return nullptr;
        }
    }
    setNumber(d, "selectors", 0);
    setNumber(d, "mapping options", 0);
    setNumber(d, "descriptor", 0);
    return d;
}
uint64_t absolute(uint64_t frames) { uint64_t t; nanoseconds_to_absolutetime(piano_audio_frames_to_ns(frames), &t); return t; }
}  // namespace

bool PianoAudioDevice::initRole(bool input, const char *deviceUID) {
    if (!super::init(nullptr)) return false;
    isInput = input;
    uid = deviceUID;
    lock = IOLockAlloc();
    statusMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, Shared, page_size, page_size);
    /* Both batching modes share this fixed ring and the same HAL contract. */
    ring = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, Shared, PIANO_AUDIO_RING_FRAMES * 2 * channels(), page_size);
    if (!lock || !statusMemory || !ring) return false;
    bzero(statusMemory->getBytesNoCopy(), page_size);
    bzero(ring->getBytesNoCopy(), ring->getLength());
    return true;
}

void PianoAudioDevice::free() {
    OSSafeReleaseNULL(statusMemory); OSSafeReleaseNULL(ring);
    if (lock) IOLockFree(lock);
    lock = nullptr;
    super::free();
}

// The description the HAL caches (HALB_UCObject::CacheProperties) and VirtualAudio classifies
// the device by. Published on the device and copied onto each user client, since the HAL reads
// some keys through the service and some through the connection.
void PianoAudioDevice::publish(IORegistryEntry *e) {
    IOLockLock(lock);
    const uint32_t modeSnap = timingMode;
    const int32_t hogSnap = hogOwner;
    const bool runningSnap = running;
    const uint32_t vol = volumePercent;
    const uint32_t volLeft = volumeLeftPercent;
    const uint32_t volRight = volumeRightPercent;
    const bool muted = masterMute;
    IOLockUnlock(lock);

    e->setProperty("device UID", uid);
    e->setProperty("device name", uid);
    e->setProperty("device manufacturer", "Xiaomi");
    e->setProperty("model UID", uid);
    setNumber(e, "transport type", TransportBuiltIn);
    setNumber(e, "clock domain", 1);   // the HAL warns that a built-in device in clock domain 0 is unusual
    const TimingProfile &tp = timingProfile(modeSnap);
    const uint32_t outLatency = tp.latency + (gTransport ? gTransport->output_latency : 0);
    const uint32_t inLatency = tp.latency + (gTransport ? gTransport->input_latency : 0);
    setNumber(e, "output latency", outLatency);
    setNumber(e, "input latency", inLatency);
    setNumber(e, "output safety offset", tp.safetyOffset);
    setNumber(e, "input safety offset", tp.safetyOffset);
    /* HAL writes modulo this field, regardless of the mapped byte capacity. */
    setNumber(e, "io buffer frame size", tp.ioBufferFrames);
    setNumber(e, "sample rate", uint64_t(fixed64(Rate)), 64);
    setNumber(e, "exclusive access owner", uint32_t(hogSnap));
    e->setProperty("is running", runningSnap ? kOSBooleanTrue : kOSBooleanFalse);
    e->setProperty("is private", kOSBooleanFalse);
    e->setProperty("supports prewarming", kOSBooleanFalse);
    e->setProperty("supports client description", kOSBooleanFalse);
    e->setProperty("wants output trap", kOSBooleanFalse);
    e->setProperty("wants input trap", kOSBooleanFalse);
    /* HALS_Device::CanBeDefaultDevice asks these through the IOAudio2
     * property path. Keep the direction-specific answers explicit. */
    e->setProperty("can be system default", kOSBooleanTrue);
    e->setProperty("can be content default", kOSBooleanTrue);
    e->setProperty("can be default", kOSBooleanTrue);
    // One direction each: the speaker device has an output stream, the mic device an input stream.
    const char *key = isInput ? "input streams" : "output streams";
    if (OSArray *a = streams(StreamID, channels(), isInput ? TerminalMicrophone : TerminalSpeaker)) {
        e->setProperty(key, a);
        a->release();
    }
    if (OSArray *a = controls(vol, volLeft, volRight, muted)) {
        e->setProperty("controls", a);
        a->release();
    }
    if (gTransport && gTransport->name) e->setProperty("piano-audio-transport", gTransport->name);
    e->setProperty("piano-audio-control-contract", "levl/vlme");
    e->setProperty("piano-audio-level-map-contract",
                   isInput ? "range-array:raw0-100:db-fixed32.32:-36-0"
                           : "range-array:raw0-100:db-fixed32.32:-42-0");
    e->setProperty("piano-audio-notification-contract", "counted-cval64:raw-integer");
    e->setProperty("piano-audio-timing-contract", tp.contract);
    e->setProperty("piano-audio-ring-contract", PIANO_AUDIO_RING_CONTRACT);
    setNumber(e, piano_audio_level_key(isInput), vol);
    e->setProperty(piano_audio_mute_key(isInput), muted ? kOSBooleanTrue : kOSBooleanFalse);
    if (isInput) {
        e->setProperty("piano-audio-input-contract", "mic-delivery1:inpt/main:stereo:db-linear:pre-HAL");
        setNumber(e, "piano-audio-input-gain-q15", muted ? 0 : piano_audio_input_q15(vol));
        e->setProperty("piano-audio-input-zero", "raw0=silence;finite-db-floor=-36;raw1-100=db-linear");
    } else {
        setNumber(e, piano_audio_left_level_key(), volLeft);
        setNumber(e, piano_audio_right_level_key(), volRight);
        setNumber(e, "piano-audio-output-gain-q15", muted ? 0 : erhai_output_volume_q15(int(vol)));
        e->setProperty("piano-audio-output-zero", "raw0=silence;finite-db-floor=-58;raw1-100=xml-curve");
    }
}

OSArray *PianoAudioDevice::controls(uint32_t vol, uint32_t volLeft, uint32_t volRight, bool muted) const {
    OSArray *a = OSArray::withCapacity(isInput ? 3 : 5);
    if (!a) return a;
    OSDictionary *level = makeControl(ControlVolume, LevelBaseClass, LevelClass, vol, false, isInput);
    OSDictionary *mute = makeControl(ControlMute, MuteBaseClass, MuteClass, muted ? 1 : 0, true, isInput);
    if (level) { a->setObject(level); level->release(); }
    if (mute) { a->setObject(mute); mute->release(); }
    if (!isInput) {
        OSDictionary *left = makeControl(ControlVolumeLeft, LevelBaseClass, LevelClass, volLeft, false, false,
                                         PIANO_AUDIO_CONTROL_ELEMENT_LEFT);
        OSDictionary *right = makeControl(ControlVolumeRight, LevelBaseClass, LevelClass, volRight, false, false,
                                          PIANO_AUDIO_CONTROL_ELEMENT_RIGHT);
        if (left) { a->setObject(left); left->release(); }
        if (right) { a->setObject(right); right->release(); }
    }
    piano_audio_add_data_source<OSDictionary, OSNumber, OSString>(a, ControlDataSource, isInput, kOSBooleanTrue,
        [](OSDictionary *d, const char *key, uint32_t v) { return setNumber(d, key, v); });
    return a;
}

bool PianoAudioDevice::start(IOService *provider) {
    if (!super::start(provider)) return false;
    if (!isInput && gTransport && gTransport->bind_output) {
        pacedOutput = true;
        wrapPeriodTicks = absolute(PIANO_AUDIO_ZERO_TIME_PERIOD);
        nanoseconds_to_absolutetime(250000ULL, &maxStepTicks);
        __atomic_store_n(&gPacedSpeaker, this, __ATOMIC_RELEASE);
    }
    publish(this);
    setProperty("IOUserClientClass", "PianoAudioUserClient");
    registerService();
    __atomic_store_n(&gPowerDevices[isInput?1:0],this,__ATOMIC_RELEASE);
    return true;
}

// Refused before a user client exists, as IOAudio2Device::newUserClient refuses (AudioDriverHost.h).
IOReturn PianoAudioDevice::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                         IOUserClient **handler) {
    static uint32_t refused;
    if (handler) *handler = nullptr;
    const AudioDriverHost host = audioDriverHost(owningTask);
    if (!host.allowed()) {
        if (__atomic_add_fetch(&refused, 1u, __ATOMIC_RELAXED) <= 8)
            IOLog("PianoAudio: %s open refused: pid %d entitlement %d platform %d\n", uid ? uid : "?",
                  proc_selfpid(), host.entitled, host.platform);
        return kIOReturnNotPrivileged;
    }
    return super::newUserClient(owningTask, securityID, type, properties, handler);
}

// The one property the HAL writes (HALB_UCObject::SetProperty, through the connection): "exclusive
// access owner", the pid holding hog mode, or -1. VirtualAudio takes hog mode on the device before
// it builds its ports, and gives up ("Unable to take hog mode") if it is refused. On the Speaker,
// the kernel's own master volume and mute of level 9 (the transport's control; root through
// IORegistryEntrySetCFProperties on the device): "piano-audio-volume" (0..100) and "piano-audio-mute" (a boolean). Other keys are
// accepted and ignored.
IOReturn PianoAudioDevice::apply(OSObject *properties, IORegistryEntry *client) {
    OSDictionary *d = OSDynamicCast(OSDictionary, properties);
    if (!d) return kIOReturnBadArgument;
    bool controlsChanged = false;
    {
        OSNumber *volume = OSDynamicCast(OSNumber, d->getObject(piano_audio_level_key(isInput)));
        OSBoolean *mute = OSDynamicCast(OSBoolean, d->getObject(piano_audio_mute_key(isInput)));
        const int v = volume && volume->unsigned32BitValue() <= 100 ? int(volume->unsigned32BitValue()) : -1;
        const int m = mute ? (mute->isTrue() ? 1 : 0) : -1;
        if (v >= 0 || m >= 0) {
            auto control = isInput ? gTransport->input_control : gTransport->control;
            if (control) control(gTransport->context, v, m);
            IOLockLock(lock);
            if (v >= 0) volumePercent = uint32_t(v);
            if (m >= 0) masterMute = m != 0;
            IOLockUnlock(lock);
            if (v >= 0) {
                setNumber(this, piano_audio_level_key(isInput), uint32_t(v));
                controlsChanged = true;
            }
            if (m >= 0) {
                setProperty(piano_audio_mute_key(isInput), m ? kOSBooleanTrue : kOSBooleanFalse);
                controlsChanged = true;
            }
        }
        if (!isInput) {
            OSNumber *leftObj = OSDynamicCast(OSNumber, d->getObject(piano_audio_left_level_key()));
            OSNumber *rightObj = OSDynamicCast(OSNumber, d->getObject(piano_audio_right_level_key()));
            const int lv = leftObj && leftObj->unsigned32BitValue() <= 100 ? int(leftObj->unsigned32BitValue()) : -1;
            const int rv = rightObj && rightObj->unsigned32BitValue() <= 100 ? int(rightObj->unsigned32BitValue()) : -1;
            if (lv >= 0 || rv >= 0) {
                if (gTransport->channel_control) gTransport->channel_control(gTransport->context, lv, rv);
                IOLockLock(lock);
                if (lv >= 0) volumeLeftPercent = uint32_t(lv);
                if (rv >= 0) volumeRightPercent = uint32_t(rv);
                IOLockUnlock(lock);
                if (lv >= 0) {
                    setNumber(this, piano_audio_left_level_key(), uint32_t(lv));
                    controlsChanged = true;
                }
                if (rv >= 0) {
                    setNumber(this, piano_audio_right_level_key(), uint32_t(rv));
                    controlsChanged = true;
                }
            }
        }
    }
    if (OSNumber *owner = OSDynamicCast(OSNumber, d->getObject("exclusive access owner"))) {
        IOLockLock(lock);
        hogOwner = int32_t(owner->unsigned32BitValue());
        IOLockUnlock(lock);
        setNumber(this, "exclusive access owner", uint32_t(hogOwner));
        if (client) setNumber(client, "exclusive access owner", uint32_t(hogOwner));
        piano_audio_dev_hog_owner = hogOwner;
    }
    if (controlsChanged) {
        /* setProperty emits the IORegistry change; rebuilding the dictionary
         * makes the new scalar/mute values visible to HAL property reads. */
        publish(this);
        if (client) publish(client);
    }
    return kIOReturnSuccess;
}

// Runs in the caller's thread (is_io_registry_entry_set_properties), so current_task() is the caller.
IOReturn PianoAudioDevice::setProperties(OSObject *properties) {
    OSDictionary *d = OSDynamicCast(OSDictionary, properties);
    const bool levelOrMute = d && (d->getObject(piano_audio_level_key(isInput)) ||
                                   d->getObject(piano_audio_mute_key(isInput)) ||
                                   (!isInput && (d->getObject(piano_audio_left_level_key()) ||
                                                 d->getObject(piano_audio_right_level_key()))));
    if (!audioDeviceControlsAllowed(levelOrMute, callerPrivilege(current_task()))) return kIOReturnNotPrivileged;
    return apply(properties, nullptr);
}

IOMemoryDescriptor *PianoAudioDevice::memory(uint32_t type) {
    if (type == StatusType) return statusMemory;
    if (type == StreamMemory + StreamID) return ring;
    return nullptr;
}

IOReturn PianoAudioDevice::startIO() {
    IOLockLock(lock);
    while (transportBusy) IOLockSleep(lock, &transportBusy, THREAD_UNINT);
    if (pacedOutput) {
        while (starting || stopping || transportBusy) {
            void *ev = starting ? &starting : stopping ? &stopping : &transportBusy;
            IOLockSleep(lock, ev, THREAD_UNINT);
        }
        if (running) { IOLockUnlock(lock); return kIOReturnSuccess; }
        if (!outputSession.begin()) { IOLockUnlock(lock); return kIOReturnNoResources; }
        reanchor = false; powerParked = false;
        startCancel = false; startResult = 0; starting = true;
        timingMode = selectedTimingMode();
        const TimingProfile &tp = timingProfile(timingMode);
        bzero(ring->getBytesNoCopy(), tp.ringFrames * 2u * channels());
        pacedDone = pacedPeriods = pacedSoundPeriods = 0;
        changeTransport(true);
        uint64_t deadline;
        clock_interval_to_deadline(2000, kMillisecondScale, &deadline);
        while (startResult == 0 && !startCancel && !__atomic_load_n(&gDeviceSleep, __ATOMIC_ACQUIRE)) {
            if (IOLockSleepDeadline(lock, &startResult, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
        }
        const bool ok = (startResult > 0) && !startCancel && !__atomic_load_n(&gDeviceSleep, __ATOMIC_ACQUIRE);
        const bool cancelled = startCancel;
        if (ok) {
            running = true;
            setProperty("is running", kOSBooleanTrue);
            IOLog("PianoAudio: HAL ring: output paced ring %u io-ring %u zero %u safety %u seed %u\n",
                  tp.ringFrames, tp.ioBufferFrames, tp.zeroTimePeriod, tp.safetyOffset, seed);
        } else {
            running = false;
            startCancel = true;
            IOLockWakeup(lock, &startResult, false);
            changeTransport(false);
            IOLog("PianoAudio: output paced StartIO failed result %d cancel %d\n", startResult, cancelled ? 1 : 0);
        }
        starting = false;
        IOLockWakeup(lock, &starting, false);
        IOLockUnlock(lock);
        return ok ? kIOReturnSuccess : (cancelled ? kIOReturnAborted : kIOReturnNotReady);
    }
    while (stopping || transportBusy) {
        if (stopping) IOLockSleep(lock, &stopping, THREAD_UNINT);
        else IOLockSleep(lock, &transportBusy, THREAD_UNINT);
    }
    if (!running) {
        reanchor=false; powerParked=false;
        /* Only kernel batching changes at StartIO. HAL has already cached the
         * fixed ring/safety/latency tuple before calling this selector. */
        timingMode = selectedTimingMode();
        const TimingProfile &tp = timingProfile(timingMode);
        bzero(ring->getBytesNoCopy(), tp.ringFrames * 2u * channels());
        EngineStatus *s = status();
        startTime = mach_absolute_time();
        s->sampleTime = 0; s->hostTime = startTime; s->seed = ++seed; s->writeEnd = 0;
        IOLog("PianoAudio: HAL ring: %s mode %u ring %u io-ring %u period %u zero %u safety %u seed %u\n",
              isInput ? "input" : "output", timingMode, tp.ringFrames, tp.ioBufferFrames,
              tp.periodFrames, tp.zeroTimePeriod, tp.safetyOffset, seed);
        __asm__ volatile("dmb ish" ::: "memory");
        running = true;
        setProperty("is running", kOSBooleanTrue);
        changeTransport(true);
        retain();
        if (kernel_thread_start(engineMain, this, &engine) == KERN_SUCCESS) thread_deallocate(engine);
        else {
            release();
            running = false;
            setProperty("is running", kOSBooleanFalse);
            changeTransport(false);
        }
    }
    const bool started = running;
    IOLockUnlock(lock);
    return started ? kIOReturnSuccess : kIOReturnNoResources;
}

IOReturn PianoAudioDevice::stopIO() {
    IOLockLock(lock);
    while (transportBusy) IOLockSleep(lock, &transportBusy, THREAD_UNINT);
    if (pacedOutput) {
        if (starting) {
            startCancel = true;
            outputSession.end();
            IOLockWakeup(lock, &startResult, false);
            while (starting) IOLockSleep(lock, &starting, THREAD_UNINT);
        }
        if (running) {
            running = false;
            setProperty("is running", kOSBooleanFalse);
            const uint64_t periodsSnap = pacedPeriods, soundSnap = pacedSoundPeriods, doneSnap = pacedDone;
            const uint64_t writeEndSnap = status()->writeEnd;
            changeTransport(false);
            IOLockUnlock(lock);
            IOLog("PianoAudio: HAL ring read: output paced periods %llu with sound %llu frames %llu write-end %llu\n",
                  (unsigned long long)periodsSnap, (unsigned long long)soundSnap,
                  (unsigned long long)doneSnap, (unsigned long long)writeEndSnap);
            return kIOReturnSuccess;
        }
        IOLockUnlock(lock);
        return kIOReturnSuccess;
    }
    if (running) {
        transportBusy = true;
        running = false; stopping = true;
        IOLockWakeup(lock,&gDeviceSleep,false);
        while (stopping) IOLockSleep(lock, &stopping, THREAD_UNINT);   // the engine thread clears it as it leaves
        setProperty("is running", kOSBooleanFalse);
        changeTransport(false);
    }
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

void PianoAudioDevice::outputReadyThunk(void *cookie, uint64_t hostTime) {
    if (auto *speaker = __atomic_load_n(&gPacedSpeaker, __ATOMIC_ACQUIRE))
        speaker->outputReady(cookie, hostTime);
}

void PianoAudioDevice::outputStoppedThunk(void *cookie, int failed) {
    if (auto *speaker = __atomic_load_n(&gPacedSpeaker, __ATOMIC_ACQUIRE))
        speaker->outputStopped(cookie, failed);
}

uint32_t PianoAudioDevice::outputPullThunk(void *cookie, int16_t *stereo, uint32_t count, uint64_t hostTime) {
    auto *speaker = __atomic_load_n(&gPacedSpeaker, __ATOMIC_ACQUIRE);
    return speaker ? speaker->pullOutput(cookie, stereo, count, hostTime) : 0;
}

void PianoAudioDevice::outputReady(void *cookie, uint64_t anchorHostTime) {
    IOLockLock(lock);
    if (__atomic_load_n(&gDeviceSleep, __ATOMIC_ACQUIRE) || startCancel ||
        !outputSession.acceptReady(cookie, anchorHostTime, starting, running)) {
        IOLockUnlock(lock);
        return;
    }
    if (starting) {
        startTime = anchorHostTime;
        outputClock.start(anchorHostTime);
        pacedDone = pacedPeriods = pacedSoundPeriods = 0;
        EngineStatus *s = status();
        s->sampleTime = 0; s->hostTime = anchorHostTime; s->writeEnd = 0;
        __asm__ volatile("dmb ish" ::: "memory");
        s->seed = ++seed;
        __asm__ volatile("dmb ish" ::: "memory");
        running = true;
        startResult = 1;
        IOLockWakeup(lock, &startResult, false);
    } else {
        const TimingProfile &tp = timingProfile(timingMode);
        bzero(ring->getBytesNoCopy(), tp.ringFrames * 2u * channels());
        startTime = anchorHostTime;
        outputClock.start(anchorHostTime);
        pacedDone = 0;
        reanchor = false;
        EngineStatus *s = status();
        s->sampleTime = 0; s->hostTime = anchorHostTime; s->writeEnd = 0;
        __asm__ volatile("dmb ish" ::: "memory");
        s->seed = ++seed;
        __asm__ volatile("dmb ish" ::: "memory");
        IOLog("PianoAudio: output paced mid-stream reanchor seed %u\n", seed);
    }
    IOLockUnlock(lock);
}

void PianoAudioDevice::outputStopped(void *cookie, int) {
    IOLockLock(lock);
    if (starting && startResult == 0 && outputSession.failStart(cookie)) {
        startResult = -1;
        IOLockWakeup(lock, &startResult, false);
    }
    IOLockUnlock(lock);
}

uint32_t PianoAudioDevice::pullOutput(void *cookie, int16_t *stereo, uint32_t count, uint64_t hostTime) {
    IOLockLock(lock);
    if (!running || !outputSession.canPull(cookie) || __atomic_load_n(&gDeviceSleep, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(lock);
        return 0;
    }
    const TimingProfile &tp = timingProfile(timingMode);
    if (reanchor) {
        pacedDone = 0;
        outputClock.start(hostTime);
        startTime = hostTime;
        EngineStatus *s = status();
        s->sampleTime = 0; s->hostTime = hostTime; s->writeEnd = 0;
        __asm__ volatile("dmb ish" ::: "memory");
        s->seed = ++seed;
        __asm__ volatile("dmb ish" ::: "memory");
        reanchor = false;
        IOLockUnlock(lock);
        return 0;
    }
    int16_t *buffer = static_cast<int16_t *>(ring->getBytesNoCopy());
    const uint32_t ch = OutputChannels;
    piano_audio_copy_from_ring(stereo, buffer, tp.ringFrames, pacedDone, count, ch);
    int any = 0;
    for (uint32_t i = 0; i < count * ch; ++i) any |= stereo[i];
    if (any) ++pacedSoundPeriods;
    piano_audio_zero_ring(buffer, tp.ringFrames, pacedDone, count, ch);
    pacedDone += count;
    ++pacedPeriods;
    if (outputClock.observe(pacedDone, hostTime, absolute(pacedDone - outputClock.sample),
                            tp.zeroTimePeriod, wrapPeriodTicks, maxStepTicks)) {
        EngineStatus *s = status();
        s->hostTime = outputClock.host;
        __asm__ volatile("dmb ish" ::: "memory");
        s->sampleTime = outputClock.sample;
        __asm__ volatile("dmb ish" ::: "memory");
    }
    piano_audio_dev_played = piano_audio_dev_played + count;
    piano_audio_dev_periods = piano_audio_dev_periods + 1;
    IOLockUnlock(lock);
    return count;
}

void PianoAudioDevice::engineMain(void *self, wait_result_t) { static_cast<PianoAudioDevice *>(self)->run(); }

// One period per pass, on the device's own clock: period n ends at startTime + n periods. The speaker device hands the period the
// hardware position just passed to the transport, then erases the ring so a client that stops writing plays silence. The mic device
// fills the period the HAL is about to read (safety-offset behind) with the transport's frames,
// or silence. The zero time stamp moves at each wrap of the ring, as IOAudioFamily's engines do.
void PianoAudioDevice::run() {
    thread_set_thread_name(current_thread(), isInput ? "piano-audio-in" : "piano-audio-out");
    int16_t *buffer = static_cast<int16_t *>(ring->getBytesNoCopy());
    const uint32_t ch = channels();
    const TimingProfile &tp = timingProfile(timingMode);
    uint64_t done = 0, soundPeriods = 0, latePeriods = 0, maxLate = 0;
    uint64_t inputDelivered = 0, firstInput = 0;
    for (;;) {
        IOLockLock(lock);
        while (running && __atomic_load_n(&gDeviceSleep,__ATOMIC_ACQUIRE)) {
            powerParked=true;
            IOLockWakeup(lock,&powerParked,false);
            IOLockSleep(lock,&gDeviceSleep,THREAD_UNINT);
        }
        powerParked=false;
        if (reanchor) {
            done = 0;
            inputDelivered = 0;
            firstInput = 0;
            reanchor = false;
        }
        const bool live = running;
        IOLockUnlock(lock);
        if (!live) break;
        const uint64_t deadline = startTime + absolute(done + tp.periodFrames);
        if (mach_absolute_time() > deadline + absolute(tp.periodFrames)) piano_audio_dev_late = piano_audio_dev_late + 1;
        else clock_delay_until(deadline);
        IOLockLock(lock);
        if (!running || __atomic_load_n(&gDeviceSleep,__ATOMIC_ACQUIRE)) {IOLockUnlock(lock); continue;}
        const uint64_t woke = mach_absolute_time();
        const uint64_t late = woke > deadline ? woke - deadline : 0;
        if (late > maxLate) maxLate = late;
        if (late > absolute(tp.periodFrames)) ++latePeriods;
        if (isInput) {
            uint32_t captured = (gTransport && gTransport->capture) ? gTransport->capture(gTransport->context, period, tp.periodFrames) : 0u;
            if (captured > tp.periodFrames) captured = tp.periodFrames;
            if (captured < tp.periodFrames) bzero(period + captured * ch, (tp.periodFrames - captured) * 2 * ch);
            piano_audio_copy_to_ring(buffer, tp.ringFrames, done, period, tp.periodFrames, ch);
            inputDelivered += captured;
            if (captured && !firstInput) firstInput = done + 1;
            piano_audio_dev_captured = piano_audio_dev_captured + captured;
        } else {
            piano_audio_copy_from_ring(period, buffer, tp.ringFrames, done, tp.periodFrames, ch);
            int any = 0;
            for (uint32_t i = 0; i < tp.periodFrames * ch; ++i) any |= period[i];
            if (any) ++soundPeriods;
            const uint32_t played = (gTransport && gTransport->play) ? gTransport->play(gTransport->context, period, tp.periodFrames) : 0u;
            piano_audio_zero_ring(buffer, tp.ringFrames, done, tp.periodFrames, ch);
            piano_audio_dev_played = piano_audio_dev_played + played;
        }
        const uint64_t before = done;
        done += tp.periodFrames;
        if (before / tp.zeroTimePeriod != done / tp.zeroTimePeriod) {
            EngineStatus *s = status();
            const uint64_t anchor = (done / tp.zeroTimePeriod) * tp.zeroTimePeriod;
            s->hostTime = startTime + absolute(anchor);
            __asm__ volatile("dmb ish" ::: "memory");
            s->sampleTime = anchor;
            __asm__ volatile("dmb ish" ::: "memory");
        }
        if (!isInput) {
            uint64_t ns; absolutetime_to_nanoseconds(late,&ns);
            // ErhaiAudio records DSP completion and producer queue occupancy.
        }
        piano_audio_dev_periods = piano_audio_dev_periods + 1;
        IOLockUnlock(lock);
    }
    IOLog("PianoAudio: HAL ring read: %s mode %u periods %llu with sound %llu frames %llu write-end %llu\n",
          isInput ? "input" : "output", timingMode, (unsigned long long)(done / tp.periodFrames),
          (unsigned long long)soundPeriods, (unsigned long long)done, (unsigned long long)status()->writeEnd);
    if (isInput) {
        IOLog("PianoAudio: mic HAL stop: seed %u requested %llu delivered %llu startup-or-missing %llu "
              "first-frame %llu read-end %llu\n",
              seed, (unsigned long long)done, (unsigned long long)inputDelivered,
              (unsigned long long)(done >= inputDelivered ? done - inputDelivered : 0ULL),
              (unsigned long long)firstInput, (unsigned long long)status()->reserved);
    }
    uint64_t maxLateNs;
    absolutetime_to_nanoseconds(maxLate, &maxLateNs);
    IOLog("PianoAudio: HAL wake: %s mode %u late-periods %llu max-us %llu\n", isInput ? "input" : "output", timingMode,
          (unsigned long long)latePeriods, (unsigned long long)(maxLateNs / 1000u));
    IOLockLock(lock);
    stopping = false;
    powerParked=false;
    IOLockWakeup(lock, &powerParked, false);
    IOLockWakeup(lock, &stopping, false);
    IOLockUnlock(lock);
    release();
}

bool PianoAudioUserClient::start(IOService *provider) {
    device = OSDynamicCast(PianoAudioDevice, provider);
    if (!device || !super::start(provider)) return false;
    notifyLock = IOLockAlloc();
    if (!notifyLock) return false;
    device->publish(this);
    piano_audio_dev_clients = piano_audio_dev_clients + 1;
    return true;
}

IOReturn PianoAudioUserClient::clientClose() {
    if (startedIO && device) device->stopIO();
    startedIO = false;
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

void PianoAudioUserClient::stop(IOService *provider) {
    piano_audio_dev_clients = piano_audio_dev_clients - 1;
    super::stop(provider);
}

void PianoAudioUserClient::free() {
    if (notifyLock) {
        IOLockLock(notifyLock);
        mach_port_t old = notificationPort;
        notificationPort = MACH_PORT_NULL;
        notificationRefCon = 0;
        while (notifyInFlight) IOLockSleep(notifyLock, &notifyInFlight, THREAD_UNINT);
        IOLockUnlock(notifyLock);
        if (old != MACH_PORT_NULL) IOUserClient::releaseNotificationPort(old);
        IOLockFree(notifyLock);
        notifyLock = nullptr;
    } else if (notificationPort != MACH_PORT_NULL) {
        IOUserClient::releaseNotificationPort(notificationPort);
        notificationPort = MACH_PORT_NULL;
        notificationRefCon = 0;
    }
    super::free();
}

IOReturn PianoAudioUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *,
                                              OSObject *, void *) {
    if (!a) return kIOReturnBadArgument;
    piano_audio_dev_last_selector = selector;
    piano_audio_dev_selectors = piano_audio_dev_selectors + 1;
    switch (selector) {
    case 0: case 10: {                                     // StartIO, StartIOWithFlags
        if (!device) return kIOReturnNotReady;
        IOReturn r = device->startIO();
        if (!r) startedIO = true;
        if (selector == 10 && a->scalarOutput && a->scalarOutputCount >= 1) { a->scalarOutput[0] = 0; a->scalarOutputCount = 1; }
        return r;
    }
    case 1: case 11:                                       // StopIO, StopIOWithFlags
        startedIO = false;
        return device ? device->stopIO() : kIOReturnNotReady;
    case 2: {                                              // SetControlValue: control UCID, integer raw value
        if (!device || !a->scalarInput || a->scalarInputCount < 2 || a->scalarInput[0] > UINT32_MAX) return kIOReturnBadArgument;
        const uint32_t id = uint32_t(a->scalarInput[0]);
        const uint64_t raw = a->scalarInput[1];
        OSDictionary *d = OSDictionary::withCapacity(1);
        if (!d) return kIOReturnNoMemory;
        IOReturn result = kIOReturnSuccess;
        if (id == ControlVolume) {
            const int p = piano_audio_control_decode(device->isInput, id, raw);
            if (p < 0 || p > 100) result = kIOReturnBadArgument;
            else if (OSNumber *n = OSNumber::withNumber(uint32_t(p), 32)) {
                d->setObject(piano_audio_level_key(device->isInput), n);
                n->release();
            } else {
                result = kIOReturnNoMemory;
            }
        } else if (id == ControlMute) {
            const int m = piano_audio_control_decode(device->isInput, id, raw);
            if (m < 0) result = kIOReturnBadArgument;
            else d->setObject(piano_audio_mute_key(device->isInput), m ? kOSBooleanTrue : kOSBooleanFalse);
        } else if (!device->isInput && (id == ControlVolumeLeft || id == ControlVolumeRight)) {
            const int p = piano_audio_control_decode(device->isInput, id, raw);
            if (p < 0 || p > 100) result = kIOReturnBadArgument;
            else if (OSNumber *n = OSNumber::withNumber(uint32_t(p), 32)) {
                d->setObject(id == ControlVolumeLeft ? piano_audio_left_level_key() : piano_audio_right_level_key(), n);
                n->release();
            } else {
                result = kIOReturnNoMemory;
            }
        } else {
            result = kIOReturnBadArgument;
        }
        if (result == kIOReturnSuccess) result = device->apply(d, this);
        d->release();
        if (!result) {
            IOLockLock(device->lock);
            const uint32_t applied = id == ControlMute ? (device->masterMute ? 1U : 0U)
                                   : id == ControlVolumeLeft ? device->volumeLeftPercent
                                   : id == ControlVolumeRight ? device->volumeRightPercent
                                   : device->volumePercent;
            IOLockUnlock(device->lock);
            const mach_msg_return_t sent = sendControlNotification(id, applied);
            // Bounded receipt/apply/send witness; no changes to transport timing.
            if (__sync_fetch_and_add(&controlLogCount, 1) < 32)
                IOLog("PianoAudio: counted-cval64:raw-integer UCID %u input %llu applied %u count 1 bytes 64 send 0x%x\n",
                      id, (unsigned long long)raw, applied, unsigned(sent));
            if (a->scalarOutput && a->scalarOutputCount >= 1) {
                a->scalarOutput[0] = applied;
                a->scalarOutputCount = 1;
            }
        }
        return result;
    }
    case 3:                                                // PerformConfigChange: none is ever requested
        return kIOReturnSuccess;
    case 4: {                                              // SetNominalSampleRate: the one rate there is
        int64_t rate = 0;
        if (a->structureInput && a->structureInputSize == sizeof rate) memcpy(&rate, a->structureInput, sizeof rate);
        return rate == fixed64(Rate) ? kIOReturnSuccess : kIOReturnUnsupported;
    }
    case 5: {                                              // SetStreamCurrentFormat: only the published format
        struct { int64_t rate; uint32_t id, flags, bytesPerPacket, framesPerPacket, bytesPerFrame, channels, bits, reserved; } f;
        if (!device || !a->structureInput || a->scalarInputCount < 1 || a->structureInputSize != sizeof f) return kIOReturnBadArgument;
        memcpy(&f, a->structureInput, sizeof f);
        return f.rate == fixed64(Rate) && f.id == FormatLinearPCM && f.channels == device->channels() && f.bits == 16
            ? kIOReturnSuccess : kIOReturnUnsupported;
    }
    case 6: case 12:                                       // SetStreamActive, SetClientDescription
        return kIOReturnSuccess;
    default:
        piano_audio_dev_bad_selectors = piano_audio_dev_bad_selectors + 1;
        return kIOReturnUnsupported;
    }
}

IOReturn PianoAudioUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
    IOMemoryDescriptor *m = device ? device->memory(type) : nullptr;
    if (!m) return kIOReturnBadArgument;
    m->retain();
    *memory = m;
    *options = 0;
    piano_audio_dev_maps = piano_audio_dev_maps + 1;
    return kIOReturnSuccess;
}

IOReturn PianoAudioUserClient::setProperties(OSObject *properties) {
    return device ? device->apply(properties, this) : kIOReturnNotReady;
}

mach_msg_return_t PianoAudioUserClient::sendControlNotification(uint32_t controlID, uint32_t applied) {
    if (!notifyLock) return MACH_SEND_INVALID_DEST;
    IOLockLock(notifyLock);
    mach_port_t port = notificationPort;
    if (port == MACH_PORT_NULL) {
        IOLockUnlock(notifyLock);
        return MACH_SEND_INVALID_DEST;
    }
    ++notifyInFlight;
    IOLockUnlock(notifyLock);
    PianoAudio2NotificationMessage message;
    piano_audio_control_notification(&message, port, controlID, applied);
    const mach_msg_return_t sent = mach_msg_send_from_kernel(&message.header, message.header.msgh_size);
    IOLockLock(notifyLock);
    if (notifyInFlight) --notifyInFlight;
    if (!notifyInFlight) IOLockWakeup(notifyLock, &notifyInFlight, false);
    IOLockUnlock(notifyLock);
    return sent;
}

IOReturn PianoAudioUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) {
    if (type != 0) return kIOReturnBadArgument;
    if (!notifyLock) return kIOReturnNotReady;
    IOLockLock(notifyLock);
    mach_port_t old = notificationPort;
    if (port != MACH_PORT_NULL) {
        notificationRefCon = refCon;
        notificationPort = port;
    } else {
        notificationRefCon = 0;
        notificationPort = MACH_PORT_NULL;
    }
    while (notifyInFlight) IOLockSleep(notifyLock, &notifyInFlight, THREAD_UNINT);
    IOLockUnlock(notifyLock);
    if (old != MACH_PORT_NULL) IOUserClient::releaseNotificationPort(old);
    return kIOReturnSuccess;
}

// OSMetaClass keeps its superclass after the vtable pointer and the reserved expansion pointer
// (libkern/c++/OSMetaClass.h: reserved, superClassLink, className). Checked against the superclass
// the class was defined with before it is changed, and the new parent must itself derive from that
// class, so every cast the C++ class allows stays true.
static bool reparent(const OSMetaClass *meta, const OSMetaClass *defined, const char *family) {
    const OSSymbol *name = OSSymbol::withCString(family);
    const OSMetaClass *parent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    const OSMetaClass **link = reinterpret_cast<const OSMetaClass **>(const_cast<OSMetaClass *>(meta)) + 2;
    bool conforms = false;
    for (const OSMetaClass *c = parent; c && !conforms; c = c->getSuperClass()) conforms = c == defined;
    if (!parent || *link != defined || !conforms) return false;
    *link = parent;
    return true;
}

// Publishes one device of a role (input/output) with its UID on a built-in nub of IOResources.
static bool publishDevice(IOService *resources, bool input, const char *uid, const char *nubName) {
    IOService *nub = OSTypeAlloc(IOService);
    if (!nub || !nub->init()) { OSSafeReleaseNULL(nub); return false; }
    nub->setName(nubName);
    nub->setProperty("built-in", kOSBooleanTrue);
    if (!nub->attach(resources)) { nub->release(); return false; }
    nub->registerService();
    PianoAudioDevice *device = OSTypeAlloc(PianoAudioDevice);
    bool ok = device && device->initRole(input, uid) && device->attach(nub) && device->start(nub);
    if (!ok && device) { if (device->getProvider()) device->detach(nub); device->release(); }
    return ok;
}

extern "C" int piano_audio_devices_stage(void) { return piano_audio_dev_stage; }

// PianoAudioTap.cpp: the tap's user client linked under IOAudio2DeviceUserClient as the Mic's is, so coreaudiod's sandbox rule for
// that class (com.apple.audio.coreaudiod.sb: iokit-open iokit-user-client-class "IOAudio2DeviceUserClient", which the Mic's user
// client passes on the tablet) admits it too, besides the extension the driver service issues for the plug-in's
// AudioServerPlugIn_IOKitUserClients. Only after the family's classes were found (piano_audio_devices_attach); 0 done, -1 not.
extern "C" int piano_audio_reparent_user_client(const OSMetaClass *meta) {
    return piano_audio_dev_stage >= 3 && reparent(meta, IOUserClient::metaClass, "IOAudio2DeviceUserClient") ? 0 : -1;
}

// The adapter serializes calls and adds each direction when its transport is ready.
static unsigned gPublishedDirections;
extern "C" int erhai_audio_devices_attach_mask(const PianoPcmTransport *transport, unsigned mask) {
    IOService *resources = IOService::getResourceService();
    if (!resources || !transport || !mask || piano_audio_dev_stage < 0) return -1;
    if (!piano_audio_dev_stage) {
        registerPianoAudioTimingSysctl();
        gTransportLock = IOLockAlloc();
        if (!gTransportLock) { piano_audio_dev_stage = -1; return -1; }
        gTransport = transport;
        piano_audio_dev_stage = 1;
        piano_audio_dev_family_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOAudio2Family");
        piano_audio_dev_stage = 2;
        if (!reparent(PianoAudioDevice::metaClass, IOService::metaClass, "IOAudio2Device") ||
            !reparent(PianoAudioUserClient::metaClass, IOUserClient::metaClass, "IOAudio2DeviceUserClient")) {
            piano_audio_dev_stage = -2;
            return -1;
        }
        piano_audio_dev_stage = 3;
    }
    if (gTransport != transport) return -1;
    if ((mask & 1) && !(gPublishedDirections & 1) &&
        publishDevice(resources, false, "Speaker", "piano-audio-out")) gPublishedDirections |= 1;
    if ((mask & 2) && !(gPublishedDirections & 2) &&
        publishDevice(resources, true, "Mic", "piano-audio-in")) gPublishedDirections |= 2;
    if (gPublishedDirections) piano_audio_dev_stage = 4;
    return int(gPublishedDirections);
}
extern "C" int piano_audio_devices_attach(const PianoPcmTransport *transport) {
    return erhai_audio_devices_attach_mask(transport, 3);
}
