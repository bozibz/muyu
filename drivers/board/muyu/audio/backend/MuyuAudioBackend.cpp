// SPDX-License-Identifier: BSD-2-Clause-Patent
// AudioReach playback and SoundWire capture share the ADSP worker.
#include "AudioChannel.h"
#include <libkern/c++/OSNumber.h>
#include <IOKit/IOPlatformExpert.h>
#include "MuyuAdspBoot.h"
#include "PlaybackAmps.h"
#include "PlaybackAmpPolicy.h"
#include "AudioRecovery.h"
#include "reach/Hardware.h"
#include "reach/AudioSequence.h"
#include "AmpBus.h"
#include "AudioGpr.h"
#include "MuyuAudioAcf.h"
#include "MuyuSpeakerEq.h"
#include "SpeakerDrc.h"
#include "SpeakerMix.h"
#include "PlaybackQuality.h"
#include "SpeakerRoute.h"
#include "DpAudioScaffold.h"
#include "output/AudioCapture.h"
#include "CaptureQuality.h"
#include "EchoReference.h"
#include "output/AudioPcm.h"
#include "output/AudioPower.h"
#include "output/AudioTap.h"
#include "output/OutputVolume.h"
#include "capture/CaptureHardware.h"
#include "capture/HardwareJobs.h"
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include "../../../../common/privilege/CallerPrivilege.h"
#include <LogLine.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <stdarg.h>
#include <sys/errno.h>

extern "C" {
#include "MuyuAdspHw.h"
#include "QcomGlink.h"
}
namespace muyuadsp {
namespace {
struct AudioConfig {
  bool play = false, tone = false, slotTest = false, coreAudio = false, audioSwapLR = false;
  bool coreAudioMic = false, micTest = false, eqEnabled = false, drcEnabled = true;
  bool captureHwEnabled = true, micIsolate = false;
  uint16_t audioAtten = 0x60;
  unsigned acfSlot = 0u;
  uint32_t speakerRotation = 0u;
  int32_t micAdcGain = -1, micDecGain = -1;
};

AudioConfig buildAudioConfig()
{
  AudioConfig cfg;
  const unsigned mode = muyuAudioMode();
  cfg.coreAudio = muyuAudioCore();
  cfg.micTest = muyuAudioMicTest();
  cfg.coreAudioMic = muyuAudioCoreMic();
  cfg.slotTest = !cfg.coreAudio && !cfg.micTest && mode == 62;
  cfg.play = !cfg.coreAudio && !cfg.micTest && (mode == 14 || mode == 30 || cfg.slotTest);
  cfg.tone = !cfg.coreAudio && !cfg.micTest && (mode == 30 || cfg.slotTest);
  cfg.audioAtten = muyuaudio::muyu_clamp_atten(adspBootArg("muyu-audio-atten", muyuaudio::kDefaultCoreAudioAtten));
  cfg.audioSwapLR = adspBootArg("muyu-audio-swap-lr", 0) != 0;
  cfg.eqEnabled = adspBootArg("muyu-audio-eq", 0) != 0;
  cfg.drcEnabled = adspBootArg("muyu-audio-drc", 1) != 0;
  cfg.captureHwEnabled = adspBootArg("muyu-audio-capture-hw", 1) != 0;
  cfg.coreAudioMic = cfg.coreAudioMic && cfg.captureHwEnabled;
  cfg.micIsolate = cfg.micTest && cfg.captureHwEnabled && adspBootArg("muyu-mic-isolate", 0) == 1u;
  cfg.acfSlot = muyuaudio::clampAcfSlot(adspBootArg("muyu-audio-acf-slot", 0));
  cfg.speakerRotation = muyu_speaker_normalize_rotation(adspBootArg("muyu-audio-rotation", 0));
  const uint32_t adcGain = adspBootArg("muyu-mic-adc-gain", 0xffffffffu);
  const uint32_t decGain = adspBootArg("muyu-mic-dec-gain", 0xffffffffu);
  if (adcGain != 0xffffffffu) cfg.micAdcGain = int32_t(adcGain > 31u ? 31u : adcGain);
  if (decGain != 0xffffffffu) cfg.micDecGain = int32_t(decGain > 84u ? 84u : decGain);
  return cfg;
}

AudioConfig gCfg;
IOService *gAudioOwner = nullptr;
IOService *audioOwner() { return gAudioOwner; }

void audioReady(uint32_t directions)
{
  if (auto *owner = audioOwner()) {
    if (directions & 1u) owner->setProperty("PlaybackTransportReady", kOSBooleanTrue);
    if (directions & 2u) owner->setProperty("CaptureTransportReady", kOSBooleanTrue);
    if (directions) owner->messageClients(kIOMessageServicePropertyChange);
  }
}

struct Window {
  IOMemoryMap *map = nullptr;
  volatile uint8_t *va = nullptr;
};

bool mapWindow(Window &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache)
{
  if (w.va) return true;
  IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
  w.map = memory ? memory->map(kIOMapAnywhere | cache) : nullptr;
  if (memory) memory->release();
  w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
  return w.va != nullptr;
}

void unmapWindow(Window &w)
{
  if (w.map) w.map->release();
  w = {};
}

uint32_t rd(const Window &w, uint64_t at)
{
  uint32_t v = 0;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(w.va + at) : "memory");
  return v;
}
void wr(const Window &w, uint64_t at, uint32_t value)
{
  __asm__ volatile("str %w0, [%1]" : : "r"(value), "r"(w.va + at) : "memory");
  __asm__ volatile("dsb sy" : : : "memory");
}

void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vlogf("MuyuAudioBackend: ", fmt, ap);
  va_end(ap);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000ULL;
}

uint64_t nowUs(void *)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000ULL;
}

void sleepUs(void *, uint32_t us)
{
  if (us >= 1000u) IOSleep(us / 1000u);
  else IODelay(us);
}

muyuaudio::AudioGpr gAudio;
muyuaudio::DspLink gDspLink;
muyuaudio::DspSession gDspSession;
uint32_t gDspFatalReports = 0;
bool gDspWasFatal = false;
IOLock *gAudioLock = nullptr;
muyuaudio::EchoReference gEcho{};
#include "MuyuPlayback.inc"
#include "MuyuCapture.inc"

void muyuAudioRunning(void *, int out, int in)
{
  if (!gAudioLock) return;
  IOLockLock(gAudioLock);
  const bool wasOut = playback.requested;
  playback.requested = out != 0;
  if (wasOut != playback.requested) capture.refreshEchoLocked(true);
  if (out && !wasOut) {
    ++playback.playbackEpoch;
    playback.requestedSink = playback.outputSink;
  }
  if (gCfg.coreAudioMic) capture.requestLocked(in != 0);
  IOLockUnlock(gAudioLock);
  wakeAudio();
}

// Paced playback pulls from the bound sink. Never acknowledge a legacy push.
unsigned muyuAudioPlay(void *, const int16_t *src, unsigned frames)
{
  if (!src || !frames || !gAudioLock) return 0;
  IOLockLock(gAudioLock);
  const bool bound = playback.outputSink.pull != nullptr;
  IOLockUnlock(gAudioLock);
  static uint32_t warned;
  if (!bound && !__atomic_exchange_n(&warned, 1u, __ATOMIC_RELAXED))
    say("legacy playback rejected: no output sink bound");
  return 0;
}

unsigned muyuAudioCapture(void *, int16_t *dst, unsigned frames)
{
  if (!gCfg.coreAudioMic || !gAudioLock || !dst || !frames) return 0;
  IOLockLock(gAudioLock);
  const unsigned n = capture.popLocked(dst, frames);
  IOLockUnlock(gAudioLock);
  return n;
}

void muyuAudioControl(void *, int level, int muted)
{
  if (!gAudioLock) return;
  IOLockLock(gAudioLock);
  const bool wasQuiet = playback.mute || !playback.volume;
  if (level >= 0) playback.volume = level > 100 ? 100u : uint32_t(level);
  if (muted >= 0) playback.mute = muted != 0;
  if (wasQuiet != (playback.mute || !playback.volume)) capture.refreshEchoLocked(true);
  const uint32_t gainQ15 = playback.mute ? 0u : uint32_t(erhai_output_volume_q15(int(playback.volume)));
  const uint32_t gainLeftQ15 =
      uint32_t(muyuaudio::muyu_channel_gain_q15(int(playback.volume), int(playback.volumeLeft), playback.mute));
  const uint32_t gainRightQ15 =
      uint32_t(muyuaudio::muyu_channel_gain_q15(int(playback.volume), int(playback.volumeRight), playback.mute));
  IOLockUnlock(gAudioLock);
  if (auto *owner = audioOwner()) {
    owner->setProperty("PlaybackGainQ15", gainQ15, 32);
    owner->setProperty("PlaybackGainLeftQ15", gainLeftQ15, 32);
    owner->setProperty("PlaybackGainRightQ15", gainRightQ15, 32);
  }
}

void muyuAudioChannelControl(void *, int left, int right)
{
  if (!gAudioLock) return;
  IOLockLock(gAudioLock);
  const bool bothQuiet = !playback.volumeLeft && !playback.volumeRight;
  if (left >= 0) playback.volumeLeft = left > 100 ? 100u : uint32_t(left);
  if (right >= 0) playback.volumeRight = right > 100 ? 100u : uint32_t(right);
  if (bothQuiet != (!playback.volumeLeft && !playback.volumeRight)) capture.refreshEchoLocked(true);
  const uint32_t gainLeftQ15 =
      uint32_t(muyuaudio::muyu_channel_gain_q15(int(playback.volume), int(playback.volumeLeft), playback.mute));
  const uint32_t gainRightQ15 =
      uint32_t(muyuaudio::muyu_channel_gain_q15(int(playback.volume), int(playback.volumeRight), playback.mute));
  IOLockUnlock(gAudioLock);
  if (auto *owner = audioOwner()) {
    owner->setProperty("PlaybackGainLeftQ15", gainLeftQ15, 32);
    owner->setProperty("PlaybackGainRightQ15", gainRightQ15, 32);
  }
}

int muyuAudioPower(void *, int sleep)
{
  if (!gAudioLock || !audioStarted() || audioStopping()) return 0;
  IOLockLock(gAudioLock);
  playback.sleeping = sleep != 0;
  capture.sleepBoundaryLocked(sleep != 0);
  if (!sleep && capture.want) ++capture.epoch;
  if (sleep) {
    playback.sleepDrainUnsafe = false;
    capture.sleepDrainUnsafe = false;
  }
  const uint32_t seq = ++playback.sleepReqSeq;
  const uint32_t capSeq = ++capture.sleepReqSeq;
  IOLockUnlock(gAudioLock);
  wakeAudio();
  const uint64_t limitMs = sleep ? uint64_t(MUYU_AUDIO_SLEEP_DRAIN_MS) : uint64_t(MUYU_AUDIO_WAKE_DRAIN_MS);
  const uint64_t startMs = nowMs();
  while ((nowMs() - startMs) < limitMs && !audioStopping()) {
    IOLockLock(gAudioLock);
    const bool done = playback.sleepAckSeq == seq && (!capture.enabled() || capture.sleepAckSeq == capSeq);
    const bool unsafe = playback.sleepDrainUnsafe || (capture.enabled() && capture.sleepDrainUnsafe);
    IOLockUnlock(gAudioLock);
    if (done) {
      if (sleep && unsafe) {
        say("sleep-contract1: audio drain finished with unconfirmed DSP unmap; DMA retained");
        return -1;
      }
      return 0;
    }
    IOSleep(10);
  }
  if (sleep) {
    say("sleep-contract1: audio drain timed out after %llu ms; DMA retained",
        static_cast<unsigned long long>(limitMs));
    return -1;
  }
  return 0;
}

void muyuAudioInputControl(void *, int level, int muted)
{
  if (!gAudioLock) return;
  IOLockLock(gAudioLock);
  capture.controlLocked(level, muted);
  const uint32_t curLevel = capture.level;
  const bool curMute = capture.mute;
  IOLockUnlock(gAudioLock);
  if (auto *owner = audioOwner()) {
    owner->setProperty("CaptureInputLevel", curLevel, 32);
    owner->setProperty("CaptureInputGainQ15",
                       uint64_t(curMute ? 0 : piano_audio_input_q15(int(curLevel))), 32);
    owner->setProperty("CaptureInputMute", curMute ? kOSBooleanTrue : kOSBooleanFalse);
  }
}

void muyuAudioBindOutput(void *, const PianoOutputSink *sink)
{
  if (!gAudioLock) return;
  IOLockLock(gAudioLock);
  playback.outputSink = sink ? *sink : PianoOutputSink{};
  IOLockUnlock(gAudioLock);
}

const PianoPcmTransport kMuyuPcmTransport = {
    "Muyu AudioReach",
    nullptr,
    480u * 4u,
    480u * 2u,
    muyuAudioRunning,
    muyuAudioPlay,
    muyuAudioCapture,
    muyuAudioControl,
    muyuAudioInputControl,
    muyuAudioBindOutput,
    muyuAudioChannelControl,
    muyuAudioPower,
};

void audioState(int up)
{
  gDspLink.state(up != 0);
  gAudio.state(up != 0, nowMs());
  say("audio adsp_apps %s", up ? "up" : "down");
}

void audioReceive(const uint8_t *data, uint32_t length)
{
  uint32_t status = 0;
  const uint64_t rxTime = mach_absolute_time();
  playback.receive(data, length, rxTime);
  capture.receive(data, length);
  if (gAudio.receive(data, length, nowMs(), status))
    say("audio GPR reply token=%u op=%#x status=%#x ready=%u", gAudio.token,
        muyuaudio::AudioGpr::word(data + 20), status, unsigned(gAudio.ready));
}

void pumpAudio()
{
  if (!gAudio.deadline) return;
  const uint64_t now = nowMs();
  if (linkBroken() || (slaveBits() & MUYU_ADSP_SMP2P_FATAL) || now >= gAudio.deadline ||
      (now >= gAudio.next && gAudio.attempts >= 20)) {
    say("audio GPR stopped attempts=%u waiting=%u broken=%u slave=%#x",
        gAudio.attempts, unsigned(gAudio.waiting), unsigned(linkBroken()), slaveBits());
    gAudio.state(false, now);
    return;
  }
  if (!audioUp() || now < gAudio.next) return;
  const uint32_t packet[] = {0x1860, 0x302, 3, 1, gAudio.token + 1, 0x01001021};
  const int rc = sendAudio(packet, sizeof packet);
  if (rc == QcomGlinkAgain) {
    gAudio.next = now + 25;
  } else if (rc != QcomGlinkOk) {
    say("audio GPR send failed rc=%d", rc);
    gAudio.state(false, now);
  } else {
    ++gAudio.token;
    ++gAudio.attempts;
    gAudio.waiting = true;
    gAudio.next = now + 800;
    say("audio GET_SPF_STATE token=%u", gAudio.token);
  }
}

void opened() { gAudio.deadline = nowMs() + 15000; }

void tick()
{
  gEcho.service();
  const bool fatalNow = linkBroken() || ((slaveBits() & MUYU_ADSP_SMP2P_FATAL) != 0);
  if (fatalNow && !gDspWasFatal) ++gDspFatalReports;
  gDspWasFatal = fatalNow;
  const unsigned dspEvents = gDspSession.observe(gDspLink, gDspFatalReports, fatalNow);
  if (dspEvents & muyuaudio::DspSession::Lost) {
    say("audio DSP session lost (link=%u fatal=%u reports=%u)",
        unsigned(gDspLink.up), unsigned(fatalNow), gDspFatalReports);
    playback.onDspLost();
    if (!capture.dspLost) capture.disconnect(true);
  }
  if (dspEvents & muyuaudio::DspSession::Back) {
    say("audio DSP session back: resetting leftover graph state");
    playback.onDspBack();
    capture.reconnect();
  }
  pumpAudio();
  playback.tick();
  capture.tick(!(playback.running && playback.seq.state == ArSeqWaiting));
}

uint64_t deadline(uint64_t now, uint64_t dl, uint64_t slept)
{
  if (slept) {
    playback.adjustAfterSleep(slept);
    capture.adjustAfterSleep(slept);
  }
  const uint64_t audioDl = playback.nextDeadline(now);
  if (audioDl && (!dl || audioDl < dl)) dl = audioDl;
  const uint64_t capDl = capture.nextDeadline(now);
  if (capDl && (!dl || capDl < dl)) dl = capDl;
  if (gAudio.deadline) {
    const uint64_t due = gAudio.next && gAudio.next < gAudio.deadline ? gAudio.next : gAudio.deadline;
    if (!dl || due < dl) dl = due;
  }
  return dl;
}

void shutdownAudio(void (*service)())
{
  if (capture.active() && !linkBroken() && !(slaveBits() & MUYU_ADSP_SMP2P_FATAL)) capture.requestStopFromThread();
  if ((playback.running && gCfg.coreAudio) || capture.active()) {
    if (playback.running && gCfg.coreAudio) playback.requestMuteAsync();
    const uint64_t audioStopDeadline = nowMs() + 1200ULL;
    while (((playback.running && gCfg.coreAudio) || capture.active()) && !linkBroken() &&
           !(slaveBits() & MUYU_ADSP_SMP2P_FATAL) && nowMs() < audioStopDeadline) {
      service();
      if (!(playback.running && gCfg.coreAudio) && !capture.active()) break;
      IOSleep(5);
    }
  }
  if (capture.active()) capture.abortOnShutdown();
  if (playback.running) playback.finish();
  // No subsequent GLINK callbacks may refer to this boot-lifetime client.
  if (gAudioLock) {
    capture.discardEarly();
    IOLockLock(gAudioLock);
    capture.setEchoLocked(false);
    auto *retired = gEcho.detach();
    IOLockUnlock(gAudioLock);
    if (retired) IOFreeData(retired, sizeof(*retired));
  }
}

const AudioClient client = {opened, audioState, audioReceive, tick, deadline, shutdownAudio};

void muyu_audio_probe_amps(bool pulse)
{
  Window pins;
  // SM8635 TLMM GPIO0 starts at 0x0f100000, SDA44 / SCL45.
  if (!mapWindow(pins, 0x0f12c000, 0x2000)) {
    say("audio I2C GPIO map failed");
    unmapWindow(pins);
    return;
  }
  muyuaudio::AmpBus bus{};
  bus.base = reinterpret_cast<volatile uint32_t *>(pins.va);
  muyuaudio::Survey result{};
  Window reset[4];
  if (pulse) {
    for (unsigned i = 0; i < 4; ++i) {
      const unsigned gpio = muyuaudio::kAmps[i].resetGpio;
      if (!mapWindow(reset[i], 0x0f100000ull + gpio * 4096ull, 4096)) {
        say("audio reset GPIO%u map failed", gpio);
        for (auto &w : reset) unmapWindow(w);
        unmapWindow(pins);
        return;
      }
      bus.reset[i] = reinterpret_cast<volatile uint32_t *>(reset[i].va);
    }
  }
  const bool idle = bus.probe(result, sleepUs, pulse);
  for (unsigned i = 0; i < (pulse ? 6u : 2u); ++i)
    say("audio GPIO%u ctl=%#x io=%#x restored=%#x/%#x",
        i < 2 ? 44u + i : unsigned(muyuaudio::kAmps[i-2].resetGpio),
        bus.ctl[i], bus.initial[i], bus.pin(i)[0], bus.pin(i)[1]);
  if (bus.acquired) {
    say("audio released SDA/SCL=%#x/%#x", bus.released[0], bus.released[1]);
    if (pulse) say("audio reset high IO=%#x/%#x/%#x/%#x", bus.resetHigh[0], bus.resetHigh[1],
                   bus.resetHigh[2], bus.resetHigh[3]);
  } else say("audio GPIO preflight refused");
  for (auto &w : reset) unmapWindow(w);
  unmapWindow(pins);
  if (!idle) {
    say("audio I2C unavailable GPIO44/45 ctl=%#x/%#x", bus.ctl[0], bus.ctl[1]);
    return;
  }
  for (unsigned i = 0; i < 4; ++i)
    say("audio I2C %s addr=%#x %s ID=%#x", muyuaudio::kAmps[i].position,
        unsigned(muyuaudio::kAmps[i].address), pianoaudio::i2cName(bus.errors[i]), unsigned(result.id[i]));
  say("audio I2C responded=%#x matched=%#x", unsigned(result.responded), unsigned(result.matched));
}

void muyu_adsp_set_audio_atten(uint16_t atten)
{
  const uint16_t clamped = muyuaudio::muyu_clamp_atten(atten);
  if (!gAudioLock) return;
  IOLockLock(gAudioLock);
  playback.targetAtten = clamped;
  playback.attenDirty = true;
  if (auto *owner = audioOwner()) {
    owner->setProperty("PlaybackAudioAtten", uint64_t(clamped), 32);
  }
  IOLockUnlock(gAudioLock);
  wakeAudio();
}

void muyu_adsp_set_audio_swap_lr(bool swapLR)
{
  if (!gAudioLock) return;
  IOLockLock(gAudioLock);
  if (playback.swapLR != swapLR) capture.refreshEchoLocked(true);
  playback.swapLR = swapLR;
  IOLockUnlock(gAudioLock);
  if (auto *owner = audioOwner()) {
    owner->setProperty("PlaybackSwapLR", swapLR ? kOSBooleanTrue : kOSBooleanFalse);
  }
}

void muyu_adsp_set_audio_rotation(unsigned degrees)
{
  const uint32_t normalized = muyu_speaker_normalize_rotation(degrees);
  if (!gAudioLock) return;
  IOLockLock(gAudioLock);
  if (playback.rotationDegrees != normalized) capture.refreshEchoLocked(true);
  playback.rotationDegrees = normalized;
  IOLockUnlock(gAudioLock);
  if (auto *owner = audioOwner()) {
    owner->setProperty("PlaybackSpeakerRotation", uint64_t(normalized), 32);
  }
}

void muyu_adsp_set_audio_eq(bool enabled)
{
  if (!gAudioLock) return;
  IOLockLock(gAudioLock);
  if (playback.eqEnabled != enabled) {
    playback.eqEnabled = enabled;
    playback.eqDirty = true;
  }
  IOLockUnlock(gAudioLock);
  if (auto *owner = audioOwner()) {
    owner->setProperty("PlaybackEqEnabled", enabled ? kOSBooleanTrue : kOSBooleanFalse);
  }
}

void muyu_adsp_set_mic_gain(int adcGain, int decGain)
{
  muyucapture::setCaptureHardwareGain(adcGain, decGain);
  if (auto *owner = audioOwner()) {
    if (adcGain >= 0) owner->setProperty("CaptureAdcGain", uint64_t(adcGain > 31 ? 31 : adcGain), 32);
    if (decGain >= 0) owner->setProperty("CaptureDecimatorGainDb", uint64_t(decGain > 84 ? 84 : decGain), 32);
  }
}

}  // namespace
}  // namespace muyuadsp

extern "C" const PianoPcmTransport *muyu_audio_pcm_transport(void)
{
  return &muyuadsp::kMuyuPcmTransport;
}

extern "C" void muyu_audio_tap_set_header(PianoTapHeader *header)
{
  if (!muyuadsp::gAudioLock) return;
  IOLockLock(muyuadsp::gAudioLock);
  muyuadsp::capture.setTapLocked(header);
  IOLockUnlock(muyuadsp::gAudioLock);
}

extern "C" int muyu_audio_tap_client(int delta)
{
  if (!muyuadsp::gCfg.coreAudioMic || !muyuadsp::gAudioLock) return 0;
  IOLockLock(muyuadsp::gAudioLock);
  const int open = muyuadsp::capture.tapClientLocked(delta);
  IOLockUnlock(muyuadsp::gAudioLock);
  muyuadsp::wakeAudio();
  return open;
}

extern "C" void muyu_audio_set_speaker_rotation(unsigned degrees)
{
  muyuadsp::muyu_adsp_set_audio_rotation(degrees);
}

using namespace muyuadsp;

class MuyuAudioBackend : public IOService {
  OSDeclareDefaultStructors(MuyuAudioBackend)
 public:
  bool start(IOService *provider) override;
  IOReturn setProperties(OSObject *properties) override;
};
OSDefineMetaClassAndStructors(MuyuAudioBackend, IOService)

bool MuyuAudioBackend::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  const unsigned mode = muyuAudioMode();
  if (!mode && !muyuAudioMicTest()) return false;
  // Claim the singleton before touching any shared mixer or hardware state.
  IOLock *lock = IOLockAlloc();
  if (!lock) return false;
  IOLock *expected = nullptr;
  if (!__atomic_compare_exchange_n(&gAudioLock, &expected, lock, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
    IOLockFree(lock);
    return false;
  }
  gCfg = buildAudioConfig();
  IOLockLock(gAudioLock);
  playback.targetAtten = gCfg.audioAtten;
  playback.swapLR = gCfg.audioSwapLR;
  playback.rotationDegrees = gCfg.speakerRotation;
  playback.eqEnabled = gCfg.eqEnabled;
  playback.drcEnabled = gCfg.drcEnabled;
  playback.acfSlot = gCfg.acfSlot;
  playback.speakerEq.reset();
  playback.speakerDrc.reset();
  IOLockUnlock(gAudioLock);
  muyucapture::setCaptureHardwareEnabled(gCfg.captureHwEnabled);
  if (gCfg.micAdcGain >= 0 || gCfg.micDecGain >= 0) {
    muyucapture::setCaptureHardwareGain(gCfg.micAdcGain, gCfg.micDecGain);
  }
  if (mode & 1u) muyu_audio_probe_amps((mode & 4u) != 0);
  if (gCfg.coreAudio && !playback.initAmpWorker()) {
    __atomic_store_n(&gAudioLock, nullptr, __ATOMIC_RELEASE);
    IOLockFree(lock);
    return false;
  }
  gAudioOwner = this;
  setProperty("muyu-audio", mode, 32);
  if (gCfg.coreAudio) {
    setProperty("PlaybackAudioAtten", uint64_t(gCfg.audioAtten), 32);
    setProperty("PlaybackAudioAttenApplied", uint64_t(0), 32);
  }
  setProperty("PlaybackEqEnabled", gCfg.eqEnabled ? kOSBooleanTrue : kOSBooleanFalse);
  setProperty("PlaybackHighPrecisionEnabled", kOSBooleanFalse);
  setProperty("PlaybackO81ProfileSelected", kOSBooleanFalse);
  setProperty("CaptureTapEchoEnabled", kOSBooleanFalse);
  setProperty("CaptureHardwareEnabled", gCfg.captureHwEnabled ? kOSBooleanTrue : kOSBooleanFalse);
  if (!registerAudio(&client)) {
    gAudioOwner = nullptr;
    playback.destroyAmpWorker();
    __atomic_store_n(&gAudioLock, nullptr, __ATOMIC_RELEASE);
    IOLockFree(lock);
    return false;
  }
  registerService();
  return true;
}

IOReturn MuyuAudioBackend::setProperties(OSObject *properties)
{
  OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
  if (!dict) return kIOReturnBadArgument;
  if (OSObject *value = dict->getObject("muyu-audio-echo")) {
    if (dict->getCount() != 1) return kIOReturnBadArgument;
    if (callerPrivilege(current_task()) != CallerPrivilege::Root) return kIOReturnNotPrivileged;
    if (!muyuAudioCore() || !gCfg.coreAudioMic || gCfg.micTest) return kIOReturnNotPermitted;
    if (!gAudioLock || gAudioOwner != this) return kIOReturnNotReady;
    bool enabled = false;
    if (auto *b = OSDynamicCast(OSBoolean, value)) enabled = b->getValue();
    else if (auto *n = OSDynamicCast(OSNumber, value)) {
      if (n->unsigned64BitValue() > 1) return kIOReturnBadArgument;
      enabled = n->unsigned32BitValue() == 1;
    } else return kIOReturnBadArgument;
    IOLockLock(gAudioLock);
    using Storage = muyuaudio::EchoReference::Storage;
    Storage *fresh = nullptr;
    if (enabled && !gEcho.hasStorage()) {
      // Allocate once on explicit opt-in, outside both the callback and
      // its lock. Another setter may win before the lock is reacquired.
      IOLockUnlock(gAudioLock);
      fresh = static_cast<Storage *>(IOMallocData(sizeof(Storage)));
      if (!fresh) return kIOReturnNoMemory;
      bzero(fresh, sizeof(Storage));
      IOLockLock(gAudioLock);
    }
    const bool stopping = audioStopping();
    const bool published = !stopping &&
        setProperty("CaptureTapEchoEnabled", enabled ? kOSBooleanTrue : kOSBooleanFalse);
    if (published) {
      if (fresh && gEcho.attach(fresh)) fresh = nullptr;
      capture.setEchoLocked(enabled);
    }
    IOLockUnlock(gAudioLock);
    if (fresh) IOFreeData(fresh, sizeof(Storage));
    if (stopping) return kIOReturnNotReady;
    wakeAudio();
    return published ? kIOReturnSuccess : kIOReturnNoMemory;
  }
  // These standalone switches never change the amp profile. Precision is
  // sampled per period, while a curve change waits for the next graph.
  OSObject *profile = dict->getObject("muyu-audio-o81-profile");
  if (OSObject *value = profile ? profile : dict->getObject("muyu-audio-precision")) {
    if (dict->getCount() != 1) return kIOReturnBadArgument;
    if (callerPrivilege(current_task()) != CallerPrivilege::Root) return kIOReturnNotPrivileged;
    if (!muyuAudioCore()) return kIOReturnNotPermitted;
    if (!gAudioLock || gAudioOwner != this) return kIOReturnNotReady;
    bool enabled;
    if (auto *b = OSDynamicCast(OSBoolean, value)) enabled = b->getValue();
    else if (auto *n = OSDynamicCast(OSNumber, value)) {
      if (n->unsigned64BitValue() > 1) return kIOReturnBadArgument;
      enabled = n->unsigned32BitValue() == 1;
    } else return kIOReturnBadArgument;
    IOLockLock(gAudioLock);
    const bool published = setProperty(profile ? "PlaybackO81ProfileSelected" : "PlaybackHighPrecisionEnabled",
                                       enabled ? kOSBooleanTrue : kOSBooleanFalse);
    if (published) {
      if (profile) playback.selectO81 = enabled;
      else playback.highPrecision = enabled;
    }
    IOLockUnlock(gAudioLock);
    return published ? kIOReturnSuccess : kIOReturnNoMemory;
  }
  OSObject *attenObj = dict->getObject("muyu-audio-atten");
  OSObject *swapObj = dict->getObject("muyu-audio-swap-lr");
  OSObject *rotObj = dict->getObject("muyu-audio-rotation");
  if (!rotObj) rotObj = dict->getObject("display-rotation");
  OSObject *eqObj = dict->getObject("muyu-audio-eq");
  OSObject *micAdcObj = dict->getObject("muyu-mic-adc-gain");
  OSObject *micDecObj = dict->getObject("muyu-mic-dec-gain");
  if (!attenObj && !swapObj && !rotObj && !eqObj && !micAdcObj && !micDecObj) return kIOReturnBadArgument;
  const bool rootOnly = attenObj || swapObj || eqObj || micAdcObj || micDecObj || dict->getCount() != 1;
  const CallerPrivilege priv = callerPrivilege(current_task());
  if (priv == CallerPrivilege::None || (rootOnly && priv != CallerPrivilege::Root)) return kIOReturnNotPrivileged;
  if ((attenObj || swapObj || rotObj || eqObj) && !muyuAudioCore()) return kIOReturnNotPermitted;
  if ((micAdcObj || micDecObj) && !muyuAudioCoreMic()) return kIOReturnNotPermitted;

  uint16_t newAtten = 0;
  bool setAtten = false;
  if (attenObj) {
    OSNumber *n = OSDynamicCast(OSNumber, attenObj);
    if (!n || n->unsigned64BitValue() > 0x3ffu) return kIOReturnBadArgument;
    newAtten = muyuaudio::muyu_clamp_atten(n->unsigned64BitValue());
    setAtten = true;
  }

  bool newSwap = false;
  bool setSwap = false;
  if (swapObj) {
    if (OSBoolean *b = OSDynamicCast(OSBoolean, swapObj)) {
      newSwap = b->getValue();
      setSwap = true;
    } else if (OSNumber *n = OSDynamicCast(OSNumber, swapObj)) {
      if (n->unsigned64BitValue() > 1) return kIOReturnBadArgument;
      newSwap = n->unsigned32BitValue() != 0;
      setSwap = true;
    } else {
      return kIOReturnBadArgument;
    }
  }

  uint32_t newRotation = 0u;
  bool setRotation = false;
  if (rotObj) {
    OSNumber *n = OSDynamicCast(OSNumber, rotObj);
    if (!n || n->unsigned64BitValue() > 360u || !muyu_speaker_rotation_valid(n->unsigned32BitValue()))
      return kIOReturnBadArgument;
    newRotation = n->unsigned32BitValue();
    setRotation = true;
  }

  bool newEq = false;
  bool setEq = false;
  if (eqObj) {
    if (OSBoolean *b = OSDynamicCast(OSBoolean, eqObj)) {
      newEq = b->getValue();
      setEq = true;
    } else if (OSNumber *n = OSDynamicCast(OSNumber, eqObj)) {
      if (n->unsigned64BitValue() > 1) return kIOReturnBadArgument;
      newEq = n->unsigned32BitValue() != 0;
      setEq = true;
    } else {
      return kIOReturnBadArgument;
    }
  }

  int micAdcGain = -1;
  if (micAdcObj) {
    OSNumber *n = OSDynamicCast(OSNumber, micAdcObj);
    if (!n || n->unsigned64BitValue() > 31u) return kIOReturnBadArgument;
    micAdcGain = int(n->unsigned32BitValue());
  }

  int micDecGain = -1;
  if (micDecObj) {
    OSNumber *n = OSDynamicCast(OSNumber, micDecObj);
    if (!n || n->unsigned64BitValue() > 84u) return kIOReturnBadArgument;
    micDecGain = int(n->unsigned32BitValue());
  }

  if (setAtten) {
    muyuadsp::muyu_adsp_set_audio_atten(newAtten);
  }
  if (setSwap) {
    muyuadsp::muyu_adsp_set_audio_swap_lr(newSwap);
  }
  if (setRotation) {
    muyuadsp::muyu_adsp_set_audio_rotation(newRotation);
  }
  if (setEq) {
    muyuadsp::muyu_adsp_set_audio_eq(newEq);
  }
  if (micAdcGain >= 0 || micDecGain >= 0) {
    muyuadsp::muyu_adsp_set_mic_gain(micAdcGain, micDecGain);
  }
  return kIOReturnSuccess;
}
