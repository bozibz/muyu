// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compile the actual capture worker and AudioReach codecs. Only its boundary
// with IOKit, GLINK, the DMA window and the slow hardware jobs is simulated.
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>
#include "AudioRecovery.h"
#include "CaptureQuality.h"
#include "echo_fixture.h"
#include "output/AudioTap.h"
#include "reach/PianoGpr.h"

namespace {
TestEcho gEcho{};
uint64_t clockMs;
bool lockHeld;
bool dispatching;
bool resetPending;
int txStatus;
int hardwareRc, stopRc;
std::vector<unsigned> paths;
unsigned onCalls, offCalls;
std::vector<std::string> messages;
std::map<std::string, uint64_t> numbers;
struct Registry {
    void setProperty(const char *name, uint64_t value, int) { numbers[name] = value; }
    void setProperty(const char *, const char *) {}
} registry;
Registry *audioOwner() { return &registry; }
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char *fmt, ...) {
    char text[512];
    va_list ap;
    va_start(ap, fmt);
    const int count = std::vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    assert(count >= 0 && size_t(count) + strlen("MuyuAudioBackend: ") <= 254);
    messages.emplace_back(text);
}
struct Config { bool coreAudioMic, micTest; bool captureHwEnabled = true, micIsolate = false; } gCfg;
struct Audio { bool ready; } gAudio;
int lock;
int *gAudioLock = &lock;
void IOLockLock(int *) { assert(!lockHeld); lockHeld = true; }
void IOLockUnlock(int *) { assert(lockHeld); lockHeld = false; }
void wakeAudio() {}
void audioReady(unsigned mask) { assert(mask == 2); }
bool audioStopping() { return false; }
bool linkBroken() { assert(!dispatching); return resetPending; }
bool audioUp() { assert(!dispatching); return !resetPending; }
uint32_t slaveBits() { return 0; }
uint64_t nowMs() { return clockMs; }
uint64_t nowUs(void *) { return clockMs * 1000; }
enum { MUYU_ADSP_SMP2P_FATAL = 1, QcomGlinkOk = 0, QcomGlinkAgain = 1 };
struct Request {
    uint32_t opcode, token, port, destination;
    uint64_t address;
    uint32_t handle;
};
std::deque<Request> pending;
int sendAudio(const uint8_t *packet, unsigned n) {
    if (txStatus != QcomGlinkOk) return txStatus;
    GprPacket g{};
    assert(gpr_decode(packet, n, &g) == GprOk);
    Request r{g.opcode, g.token, g.src_port, g.dst_port, 0, 0};
    if (g.opcode == AR_OP_READ) {
        assert(g.payload_bytes == 32);
        memcpy(&r.address, g.payload, 8);
        memcpy(&r.handle, g.payload + 8, 4);
    }
    pending.push_back(r);
    return QcomGlinkOk;
}

namespace muyupcm {
constexpr unsigned pcmDirectionBytes = 32768, pcmIova = 0x10000000;
alignas(64) uint8_t dma[2 * pcmDirectionBytes];
bool preparePcmWindow() { return true; }
void *pcmAt(unsigned offset) {
    assert(offset >= pcmDirectionBytes && offset < sizeof dma);
    return dma + offset;
}
void dmaInvalidate(void *p, unsigned count) {
    auto *bytes = static_cast<uint8_t *>(p);
    assert(bytes >= dma + pcmDirectionBytes && bytes + count <= dma + sizeof dma);
}
}
namespace muyucapture {
using Action = int (*)(void *);
bool initializeHardwareJobs(int *, void (*)()) {return true;}
bool hasHardwareAction(Action) {return false;}
int captureHardwareOn(void *) {paths.push_back(3); ++onCalls; return hardwareRc;}
int captureTestAmic1(void *) {paths.push_back(1); ++onCalls; return hardwareRc;}
int captureTestAmic5(void *) {paths.push_back(2); ++onCalls; return hardwareRc;}
int captureHardwareOff(void *) {++offCalls; return stopRc;}
int runHardwareAction(Action a, void *ctx) {return a(ctx);}
void captureHardwareOnDspReconnect(void *) {}
void cancelHardwareJobs() {}
}

#include "backend/MuyuCapture.inc"

void reset(bool selfTest = false) {
    gEcho.arm(false);
    gEcho.reset();
    gEcho.stats = {};
    assert(!lockHeld);
    capture = {};
    clockMs = 1;
    paths.clear();
    txStatus = hardwareRc = stopRc = 0;
    resetPending = false;
    onCalls = offCalls = 0;
    pending.clear();
    numbers.clear();
    messages.clear();
    gCfg = {!selfTest, selfTest};
    gAudio.ready = true;
    memset(muyupcm::dma, 0, sizeof muyupcm::dma);
}
Request pop() {
    assert(!pending.empty());
    const Request r = pending.front();
    pending.pop_front();
    return r;
}
void deliver(const Request &r, uint32_t op, const uint32_t *words, unsigned count) {
    GprPacket g{};
    g.opcode = op;
    g.token = r.token;
    g.src_domain = GPR_DOMAIN_ADSP;
    g.dst_domain = GPR_DOMAIN_APPS;
    g.src_port = r.destination;
    g.dst_port = r.port;
    uint8_t buf[GPR_MAX_PACKET]{};
    const unsigned n = gpr_encode(buf, sizeof buf, &g, words, count * 4);
    assert(n);
    assert(!dispatching);
    dispatching = true;
    capture.receive(buf, n);
    dispatching = false;
}
void ack(const Request &r, uint32_t status = 0) {
    assert(r.opcode != AR_OP_READ);
    if (r.opcode == AR_OP_MEM_MAP && !status) {
        const uint32_t handle = 0x6734u;
        deliver(r, AR_OP_MEM_MAP_DONE, &handle, 1);
    } else if (r.opcode == AR_OP_PRM_REQUEST || r.opcode == AR_OP_PRM_RELEASE) {
        deliver(r, r.opcode == AR_OP_PRM_REQUEST ? AR_OP_PRM_REQUEST_DONE : AR_OP_PRM_RELEASE_DONE, &status, 1);
    } else {
        uint32_t words[] = {r.opcode, status};
        deliver(r, GPR_OP_BASIC_RESULT, words, 2);
    }
}
void respond(const Request &r, int16_t left, int16_t right, unsigned frames = 240, unsigned offset = 0) {
    assert(r.opcode == AR_OP_READ && frames <= 240 && offset % 4 == 0 && offset + frames * 4 <= 960);
    if (frames) {
        auto *p = static_cast<int16_t *>(muyupcm::pcmAt(uint32_t(r.address) - muyupcm::pcmIova + offset));
        for (unsigned i = 0; i < frames; ++i) {
            p[2*i] = left;
            p[2*i+1] = right;
        }
    }
    uint32_t words[15] = {0, uint32_t(r.address), uint32_t(r.address >> 32), r.handle, frames * 4, offset};
    deliver(r, AR_OP_READ_DONE, words, offset ? 15 : 14);
}
void step(unsigned ms = 1) {
    clockMs += ms;
    capture.tick(true);
    assert(!lockHeld);
}
void request(bool want) {
    IOLockLock(gAudioLock);
    capture.requestLocked(want);
    IOLockUnlock(gAudioLock);
}
void advanceToStream() {
    for (unsigned i = 0; i < 128 && !capture.streaming; ++i) {
        step();
        if (!pending.empty() && pending.front().opcode != AR_OP_READ) ack(pop());
    }
    assert(capture.streaming && pending.size() == Capture::kDepth);
}
void drain() {
    for (unsigned i = 0; i < 128 && (capture.active() || !pending.empty()); ++i) {
        if (!pending.empty()) {
            const auto r = pop();
            if (r.opcode == AR_OP_READ) respond(r, 111, -202);
            else ack(r);
        }
        step();
    }
    assert(!capture.active() && pending.empty());
}

void testStereoMeter() {
    using muyuaudio::StereoMeter;
    StereoMeter m{}, copied{}, alternate{}, oneSided{}, split{};
    assert(!strcmp(m.signal(), "unavailable") && !m.add(nullptr, 1));
    const int16_t extremes[] = {-32768, 32767, 32767, -32768, 0, 0, 1, 1};
    assert(m.add(extremes, 4));
    assert(m.frames() == 4 && m.identical == 2 && m.combined().frames == 8);
    assert(m.channel[0].peak == 32768 && m.channel[1].clipped == 2);
    assert(m.product == -2147418111LL);
    assert(StereoMeter::rms(m.channel[0]) == 23170);
    assert(split.add(extremes, 1) && split.add(extremes+2, 3));
    assert(split.product == m.product && split.channel[0].squares == m.channel[0].squares);
    const int16_t a[] = {1000, 0, 0, -1000}, b[] = {1000, 0, -1000, 0}, c[] = {1000, 1000, -1000, -1000};
    for (unsigned i = 0; i < 48360; ++i) {
        alternate.add(a, 2); oneSided.add(b, 2); copied.add(c, 2);
    }
    const auto av = alternate.combined(), bv = oneSided.combined();
    assert(av.frames == 193440 && av.nonzero == bv.nonzero && av.sum == bv.sum &&
           av.squares == bv.squares && av.peak == bv.peak && av.clipped == bv.clipped);
    assert(!strcmp(alternate.signal(), "different") && !strcmp(oneSided.signal(), "right-silent"));
    assert(!strcmp(copied.signal(), "identical") && copied.identical == 96720);
    m = {};
    m.add(extremes+4, 1);
    assert(!strcmp(m.signal(), "silent"));
    const int16_t r[] = {0, -32768};
    m = {};
    m.add(r, 1);
    assert(!strcmp(m.signal(), "left-silent") && StereoMeter::rms(m.channel[1]) == 32768);
    m.channel[0].frames = UINT32_MAX;
    assert(!m.add(r, 1) && !strcmp(m.signal(), "unavailable"));
}

void testMicWindow() {
    reset(true);
    step();
    assert(capture.micTestArmed && !capture.want && !capture.active());
    step(4999);
    assert(!capture.micTestStarted);
    step();
    advanceToStream();
    for (int i = 0; i < 400; ++i) {
        respond(pop(), i&1 ? 110 : -110, i%4 < 2 ? 20 : -20);
        step(5);
    }
    assert(capture.micTestStopping && !capture.want && capture.pump.in_flight == 3);
    drain();
    assert(capture.nextDeadline(clockMs) != 0);
    step();
    assert(capture.micTestDone && !capture.streaming && onCalls == 1 && offCalls == 1);
    assert(capture.meter.frames() == 96720 && capture.meter.combined().frames == 193440);
    assert(numbers.at("CaptureTestComplete") == 1 && numbers.at("CaptureStereoFrames") == 96720);
    // The final three already-issued reads drain with {111, -202}.
    assert(numbers.at("CaptureTestLeftRMS") == 110 && numbers.at("CaptureTestRightRMS") == 26);
    for (const auto &s : messages) if (s.find("muyu mic-test: ") == 0) puts(s.c_str());
    assert(capture.nextDeadline(clockMs) == 0);
    reset(true);
    hardwareRc = -19;
    step(); step(5000);
    drain();
    step(30000);
    assert(!capture.want && capture.micTestDone && numbers.at("CaptureTestComplete") == 0);
}

void testPartialReadEvidence() {
    // Reproduce both the observed 576-byte first completion and a later
    // partial completion. Never substitute silence or relax the gate.
    for (unsigned partial : {1u, 171u, 400u}) {
        reset(true);
        gCfg.micIsolate = true;
        step();
        step(5000);
        advanceToStream();
        assert(numbers.at("CaptureInitialReadDepth") == Capture::kDepth);
        for (unsigned t = 1; t <= 400; ++t) {
            respond(pop(), 105, -507, t == partial ? 144 : 240);
            step(5);
        }
        drain();
        step();
        assert(capture.micTestDone && capture.micTestStopping);
        assert(capture.pump.returned == 403u && capture.pump.short_returns == 1u);
        assert(capture.meter.frames() == 403u * 240u - 96u);
        assert(numbers.at("CaptureFirstReadBytes") == (partial == 1 ? 576u : 960u));
        assert(numbers.at("CaptureFirstShortPeriod") == partial);
        assert(numbers.at("CaptureFirstShortBytes") == 576u);
        assert(numbers.at("CaptureTestComplete") == 0u && !capture.testComplete());
        assert(numbers.at("CaptureIsolationWindows") == 0u);
        assert(numbers.at("CaptureIsolationResult") == muyuaudio::MicIsolation::Incomplete);
        assert(!capture.active() && onCalls == 1 && offCalls == 1);
    }
}

void testIsolation(const char *output) {
    using Isolation = muyuaudio::MicIsolation;
    for (unsigned trial = 0; trial <= 6; ++trial) {
        reset(true);
        gCfg.micIsolate = true;
        step();
        step(5000);
        for (unsigned pass = 0; pass < 3; ++pass) {
            advanceToStream();
            assert(paths.size() == pass + 1 && paths.back() == (pass ? pass : 3u));
            if (trial == 6 && pass == 1) stopRc = -5;
            for (unsigned t = 0; t < 400; ++t) {
                const int16_t sign = t & 1 ? -1 : 1;
                int16_t l = pass == 2 ? 0 : 1024 * sign, r = pass == 1 ? 0 : (t%4 < 2 ? 950 : -950);
                if (trial == 1) std::swap(l, r);
                if (trial == 2) r = l;
                if (trial == 3) r = l = 0;
                if (trial == 4) l = 32767;
                if (trial == 5) l = r = -2000;  // DC bias must not pass.
                respond(pop(), l, r);
                step(5);
            }
            assert(capture.micTestStopping);
            while (!pending.empty() && pending.front().opcode == AR_OP_READ) respond(pop(), 0, 0);
            drain();
            step();
            if (capture.micTestDone) break;
            step(250);
        }
        if (trial == 0 && output) {
            FILE *log = fopen(output, "w");
            assert(log);
            for (const auto &line : messages) fprintf(log, "%s\n", line.c_str());
            assert(!fclose(log));
        }
        const auto expected = trial == 0 ? Isolation::Mapped : trial == 1 ? Isolation::Reversed :
                              trial == 2 ? Isolation::Copied : trial == 6 ? Isolation::Incomplete : Isolation::Inconclusive;
        if (numbers.at("CaptureIsolationResult") != expected) {
            fprintf(stderr, "isolation scenario %u expected %u\n", trial, unsigned(expected));
            for (const auto &line : messages) if (line.find("mic-isolation") != std::string::npos) fprintf(stderr, "%s\n", line.c_str());
        }
        assert(numbers.at("CaptureIsolationResult") == expected);
        assert(numbers.at("CaptureFirstShortPeriod") == 0 && numbers.at("CaptureFirstShortBytes") == 0);
        assert(capture.micTestDone && capture.nextDeadline(clockMs) == 0);
        assert(onCalls == (trial == 6 ? 2u : 3u) && offCalls == onCalls);
        assert(numbers.at("CaptureIsolationWindows") == (trial == 6 ? 1u : 3u));
        assert(!capture.frames && !capture.want && !capture.streaming);
    }
    reset(true);
    gCfg.micIsolate = true;
    step();
    ++capture.sleepReqSeq;
    step(5000);
    assert(capture.micTestDone && !onCalls && !capture.want);
    assert(numbers.at("CaptureIsolationResult") == Isolation::Incomplete);
    assert(capture.nextDeadline(clockMs) == 0);
    reset();
    gCfg.captureHwEnabled = false;
    request(true);
    step();
    assert(!capture.enabled() && !capture.initialized && !capture.readyPublished && !onCalls);
    assert(capture.nextDeadline(clockMs) == 0);
    reset();
    gCfg.micIsolate = true; // Cannot select an isolated source during ordinary CoreAudio use.
    request(true);
    advanceToStream();
    assert(paths.size() == 1 && paths.front() == 3);
    request(false);
    drain();
    assert(!capture.meter.frames() && !numbers.count("CaptureIsolationResult"));
    puts("dual mic: worker isolated, swapped, duplicated, quiet, clipped, DC, teardown, interrupted and HAL paths passed");
}

void testDelivery() {
    reset();
    step();
    assert(!capture.active() && !capture.want && !capture.micTestArmed);
    request(true); advanceToStream();
    respond(pop(), 321, -453, 11, 8);
    int16_t lr[24]{};
    assert(capture.popLocked(lr, 12) == 11 && lr[20] == 321 && lr[21] == -453 && lr[22] == 0);
    assert(capture.meter.frames() == 0);
    respond(pop(), 321, 454, 0);
    assert(!capture.frames && capture.pump.zero_returns == 1);
    capture.controlLocked(100, 1);
    respond(pop(), 123, -456, 2);
    assert(capture.popLocked(lr, 2) == 2 && lr[0] == 0 && lr[1] == 0);
    request(false);
    drain();
    assert(numbers.at("CaptureShortPeriods") == 3 && numbers.at("CaptureEmptyPeriods") == 1);
    assert(!numbers.count("CaptureTestComplete") && capture.meter.frames() == 0);
    reset();
    capture.requestStopFromThread();
    capture.abortOnShutdown();
}

void testReaderBoundaries() {
    alignas(64) static unsigned char memory[PIANO_TAP_BYTES]{};
    auto *tap = reinterpret_cast<PianoTapHeader *>(memory);
    for (unsigned mode = 0; mode < 3; ++mode) {
        reset();
        audio_tap_init(tap);
        capture.setTapLocked(tap);
        capture.tapClientLocked(1);
        request(true); advanceToStream();
        respond(pop(), 123, 321);
        step(5);
        assert(capture.frames == 240 && audio_tap_written(tap) == 240);
        const auto run = tap->run;
        if (mode == 2) capture.sleepBoundaryLocked(true);
        else capture.controlLocked(mode == 1 ? 0 : 100, mode == 0);
        assert(tap->run != run && !capture.frames);
        respond(pop(), 876, -965);
        assert(audio_tap_written(tap) == (mode == 2 ? 240u : 480u));
        for (unsigned i=0; i<=PIANO_TAP_SAMPLE_MASK; ++i) assert(!audio_tap_ring_ro(tap)[i]);
        if (mode == 2) capture.sleepBoundaryLocked(false);
        else capture.controlLocked(100,0);
        const auto written = audio_tap_written(tap);
        int16_t dst[480]{};
        assert(!capture.popLocked(dst,240));
        // An old request returned after unmute must not cross the boundary.
        respond(pop(), 711, -333);
        assert(!capture.frames && audio_tap_written(tap) == written);
        capture.tapClientLocked(-1); request(false); drain();
    }
}

void testEarlyCapture(const char *report) {
    alignas(64) static unsigned char memory[PIANO_TAP_BYTES]{};
    auto *tap = reinterpret_cast<PianoTapHeader *>(memory);
    auto source = [](int t) {
        if (t < 0) return 0;
        uint32_t x = uint32_t(t)+4552;
        x ^= x>>16; x *= 0x85ebca6bu; x ^= x>>13; x *= 0xc2b2ae35u; x ^= x>>16;
        return int(x>>17)-16384;
    };
    enum Mode { Timely, Miss, Mute, Reopen, Sleep, BadSlot, Stop, Removed, Late };
    for (const int delay : {0,48,96,180,239,240,480}) {
      for (unsigned mode=Timely; mode<=Late; ++mode) {
        if (mode!=Timely && delay) continue;
        reset();
        audio_tap_init(tap);
        capture.setTapLocked(tap);
        capture.tapClientLocked(1);
        capture.setEchoLocked(true);
        request(true); advanceToStream();
        uint64_t dry=0, wet=0;
        for (int period=0; period<96; ++period) {
            const int base=period*480;
            int16_t tdm[480*4]{};
            for (int i=0;i<480*4;++i) tdm[i]=int16_t(source(base+i/4));
            const auto ticket=gEcho.ticket();
            auto sendMic=[&](int offset){
                const auto r=pop();
                auto *p=static_cast<int16_t *>(muyupcm::pcmAt(uint32_t(r.address)-muyupcm::pcmIova));
                int16_t raw[480]{};
                for(int i=0;i<240;++i) p[2*i]=p[2*i+1]=int16_t(source(base+i+offset-delay)/2);
                const uint32_t words[14]={0,uint32_t(r.address),uint32_t(r.address>>32),r.handle,960,0};
                deliver(r,AR_OP_READ_DONE,words,14);
                // Waiting for a WRITE_DONE cannot delay the raw consumer.
                assert(capture.popLocked(raw,240)==240 && !memcmp(raw,p,sizeof raw));
                memset(p,0x55,sizeof raw); // no queued DMA pointers
                step(0);
            };
            const auto start=audio_tap_written(tap);
            sendMic(0);
            if (period>=10 && delay<240) {
                assert(capture.early.echo && audio_tap_written(tap)==start);
                assert(capture.nextDeadline(clockMs)<=clockMs+6);
            }
            if (period==10 && mode!=Timely) {
                if (mode==Mute) { capture.controlLocked(-1,1); capture.controlLocked(-1,0); }
                if (mode==Reopen) { capture.tapClientLocked(-1); capture.tapClientLocked(1); }
                if (mode==Sleep) { capture.sleepBoundaryLocked(true); capture.sleepBoundaryLocked(false); }
                if (mode==Stop) capture.setEchoLocked(false);
                if (mode==Removed) capture.setTapLocked(nullptr);
                clockMs += mode==Miss || mode==Late ? 6u:5u;
                if (mode!=Miss) gEcho.reference(mode==BadSlot?nullptr:tdm,ticket,period,uint32_t(clockMs));
                step(0);
                assert(!capture.early.echo);
                for(auto s:capture.early.samples) assert(!s);
                if (mode==Miss || mode==Late || mode==BadSlot) {
                    assert(capture.earlyLate==1 && audio_tap_written(tap)==start+240);
                    int16_t out[480]{};
                    assert(audio_tap_read(tap,start,out,240,2,480));
                    for(int i=0;i<240;++i) assert(out[2*i]==source(base+i)/2 && out[2*i]==out[2*i+1]);
                } else {
                    assert(capture.earlyDiscarded==1 && audio_tap_written(tap)==start);
                    for (unsigned i=0;i<=PIANO_TAP_SAMPLE_MASK;++i) assert(!audio_tap_ring_ro(tap)[i]);
                }
                break;
            }
            clockMs+=5;
            gEcho.reference(tdm,ticket,period,uint32_t(clockMs));
            sendMic(240);
            assert(audio_tap_written(tap)==start+480);
            int16_t out[960]{};
            assert(audio_tap_read(tap,start,out,480,2,960));
            if (period>=10) for(int i=0;i<480;++i) {
                const int x=source(base+i-delay)/2,y=out[2*i];
                assert(out[2*i+1]==y);
                dry+=uint64_t(x*x); wet+=uint64_t(y*y);
            }
            step(5);
        }
        if (mode==Timely) {
            assert(wet && 16*wet<dry && !capture.earlyLate && !capture.earlyDiscarded);
            assert(capture.earlyCount==capture.earlyAligned);
            if (delay<240) assert(capture.earlyAligned>=85);
            capture.publishStats();
            assert(numbers.at("CaptureEchoSnapshot") && !(numbers.at("CaptureEchoSnapshot") & 1));
            assert(numbers.at("CaptureEchoPendingPeriods")==0);
            assert(numbers.at("CaptureEchoCandidateFrames")==numbers.at("CaptureEchoReducedFrames")+
                   numbers.at("CaptureEchoBypassPeriods")*Capture::kPeriodFrames);
            if (report && delay==96) {
                auto *f=std::fopen(report,"w");
                assert(f);
                for(const auto &[key,value] : numbers) {
                    if (key.starts_with("CaptureEcho"))
                        std::fprintf(f,"%s %llu\n",key.c_str(),(unsigned long long)value);
                }
                assert(std::fclose(f)==0);
            }
            std::printf("early mic delay=%d confirmed=%llu energy=%llu/%llu\n",delay,
                (unsigned long long)capture.earlyAligned,(unsigned long long)dry,(unsigned long long)wet);
        }
        capture.tapClientLocked(-1);
        request(false); drain();
      }
    }
}

void testEchoTap() {
    alignas(64) static unsigned char memory[PIANO_TAP_BYTES]{};
    auto *tap = reinterpret_cast<PianoTapHeader *>(memory);
    int16_t tdm[480*4]{};
    uint32_t seed=43;
    for (unsigned i=0; i<480; ++i) {
        seed=seed*1664525u+1013904223u;
        for (unsigned ch=0; ch<4; ++ch) tdm[4*i+ch]=int16_t(seed>>16)/2;
    }
    for (unsigned mode=0; mode<7; ++mode) {
        reset();
        audio_tap_init(tap);
        capture.setTapLocked(tap);
        capture.tapClientLocked(1);
        assert(!capture.echoEnabled && !(gEcho.ticket() & 1u));
        if (mode!=6) capture.setEchoLocked(true);
        request(true); advanceToStream();
        const auto first=pop(), second=pop(), third=pop();
        if (mode==4) clockMs+=200;
        gEcho.reference(tdm,gEcho.ticket(),10,uint32_t(clockMs));
        auto reply = [&](const Request &r, unsigned part, unsigned n) {
            auto *p=static_cast<int16_t *>(muyupcm::pcmAt(uint32_t(r.address)-muyupcm::pcmIova));
            for (unsigned i=0;i<n;++i) p[2*i]=p[2*i+1]=tdm[4*(i+part*240)]/2;
            const uint32_t words[14]={0,uint32_t(r.address),uint32_t(r.address>>32),r.handle,n*4,0};
            deliver(r, AR_OP_READ_DONE, words, 14);
        };
        reply(first,0,240);
        clockMs+=5;
        if (mode==1 || mode==2) reply(second,1,mode==1 ? 0 : 12);
        if (mode==5) clockMs+=50;
        reply(mode==1 || mode==2 || mode==3 ? third : second,1,240);
        assert(gEcho.stats.reducedFrames == (mode==0 ? 240u : 0u));
        assert(mode==6 ? !gEcho.stats.referenceFrames : gEcho.stats.referenceFrames==480);
        int16_t raw[960]{}, filtered[960]{};
        if (mode==0 || mode==6) {
            assert(capture.popLocked(raw,480)==480 && audio_tap_read(tap,0,filtered,480,2,960));
            for (unsigned i=0;i<480;++i) assert(raw[2*i]==tdm[4*i]/2 && raw[2*i]==raw[2*i+1]);
            assert((!memcmp(raw,filtered,sizeof raw)) == (mode==6));
            assert(!memcmp(raw,filtered,480*sizeof(int16_t)));
        }
        if (mode==3) pending.push_front(second);
        if (mode==0 || mode>=4) pending.push_front(third);
        capture.tapClientLocked(-1);
        assert(!(gEcho.ticket()&1));
        request(false); drain();
    }
}

void testRecycledRead() {
    reset();
    request(true);
    advanceToStream();
    const auto first = pending.front();
    for (unsigned i = 0; i < Capture::kSlots; ++i) {
        respond(pop(), -17, 90);
        step(5);
    }
    const auto next = pending.front();
    assert(first.address == next.address && first.handle == next.handle);
    const auto frames = capture.frames;
    // Replay the first completion after slot zero was issued a second time.
    const uint32_t words[14] = {0, uint32_t(first.address), uint32_t(first.address >> 32), first.handle, 960};
    deliver(first, AR_OP_READ_DONE, words, 14);
    assert(capture.streaming && capture.frames == frames && capture.pump.in_flight == Capture::kDepth);
    assert(capture.pump.stale == 1 && capture.pump.errors == 0);
    assert(next.token != first.token);
    respond(pop(), 234, -531);
    assert(capture.frames == frames + Capture::kPeriodFrames);
    request(false);
    drain();
    request(true);
    advanceToStream();
    deliver(next, AR_OP_READ_DONE, words, 14);
    assert(!capture.frames && !capture.pump.returned && capture.pump.stale == 1);
    request(false);
    drain();

    reset();
    capture.nextReadToken = 0x6ffffffe;
    request(true); advanceToStream();
    assert(pending[0].token == 0x6ffffffe && pending[1].token == 0x6fffffff);
    assert(pending[2].token == 0x60000000 && pending[3].token == 0x60000001);
    // A later slot can complete first. Its duplicate must not contribute PCM.
    auto late = pending.back();
    pending.pop_back();
    respond(late, 1, 2);
    respond(late, 1, 2);
    assert(capture.frames == 240 && capture.pump.stale == 1 && capture.pump.in_flight == 3);
    request(false);
    drain();
}

void testIndependentReaders() {
    reset();
    alignas(64) static uint8_t memory[PIANO_TAP_BYTES]{};
    auto *tap = reinterpret_cast<PianoTapHeader *>(memory);
    audio_tap_init(tap);
    capture.setTapLocked(tap);
    assert(capture.tapClientLocked(1) == 1);
    request(true);
    advanceToStream();
    // The shared transport remains live. A reopened HAL cannot consume a
    // request that was already queued while its old instance was alive.
    const auto epoch = capture.epoch;
    request(false);
    request(true);
    for (unsigned i = 0; i < Capture::kDepth; ++i) {
        respond(pop(), 5, -6);
        step(5);
    }
    assert(capture.epoch == epoch && capture.frames == 0 && audio_tap_written(tap) == 960);
    respond(pop(), 11, 22);
    step(5);
    int16_t lr[480]{};
    assert(capture.popLocked(lr, 240) == 240 && lr[0] == 11 && lr[1] == 22);
    assert(audio_tap_written(tap) == 1200);
    assert(!audio_tap_read(tap, 1199, lr, 2, 2, 480));
    assert(!audio_tap_read(tap, 1201, lr, 1, 2, 480));

    // Conversely, an open HAL keeps receiving while tap clients restart.
    const auto oldRun = tap->run;
    assert(capture.tapClientLocked(-1) == 0);
    respond(pop(), 7, -8);
    step(5);
    assert(audio_tap_written(tap) == 1200);
    assert(capture.tapClientLocked(1) == 1 && tap->run != oldRun);
    for (unsigned i = 0; i < Capture::kDepth; ++i) {
        respond(pop(), 21, 42);
        step(5);
    }
    assert(capture.frames == 1200 && capture.epoch == epoch && audio_tap_written(tap) == 1200);
    respond(pop(), 31, -77);
    assert(audio_tap_read(tap, 1200, lr, 240, 2, 480) && lr[0] == 31 && lr[1] == -77);
    assert(onCalls == 1 && offCalls == 0);
    capture.tapClientLocked(-1);
    request(false);
    drain();
    assert(offCalls == 1);
}

void testCompletionValidation() {
    for (int scenario = 0; scenario < 5; ++scenario) {
        reset();
        request(true);
        advanceToStream();
        auto r = pop();
        uint32_t words[15] = {0, uint32_t(r.address), uint32_t(r.address >> 32), r.handle, 960};
        if (scenario == 0) ++words[3];         // wrong handle
        if (scenario == 1) words[1] += 960;    // another busy slot
        if (scenario == 2) words[4] += 4;      // overrun
        if (scenario == 3) words[4] -= 2;      // fractional stereo frame
        if (scenario == 4) words[5] = 4;       // valid offset but end beyond slot
        deliver(r, AR_OP_READ_DONE, words, 15);
        assert(!capture.streaming && !capture.frames && capture.graph.error == ArSeqErrAnswer);
        request(false);
        drain();
    }
}

void testBackpressure() {
    reset();
    request(true);
    step();
    assert(capture.nextDeadline(clockMs) == clockMs);
    txStatus = QcomGlinkAgain;
    step();
    assert(capture.bytes && pending.empty());
    step(muyuaudio::kAnswerTimeoutMs);
    assert(!capture.bytes && capture.clocks.state == ArSeqFailed && !capture.clocksLeft.uncertain());
    assert(!capture.clocks.undo_errors && !onCalls); // no votes made it to the DSP

    reset();
    request(true); advanceToStream();
    respond(pop(), 10, 20);
    txStatus = QcomGlinkAgain;
    step();
    assert(capture.bytes && pending.size() == 3);
    request(false);
    step();
    assert(!capture.bytes && capture.pump.in_flight == 3);
    txStatus = QcomGlinkOk;
    drain();
    assert(capture.pump.returned == 4 && capture.stops == 1);

    reset();
    request(true); advanceToStream();
    respond(pop(), 10, 20);
    txStatus = QcomGlinkAgain;
    step();
    step(1501);
    assert(!capture.streaming && capture.graph.error == ArSeqErrTimeout);
    // No stale READ after the first failure, even when sending the undo fails.
    txStatus = QcomGlinkOk;
    request(false);
    drain();
    assert(capture.pump.returned == 1);
}

void testCleanup(unsigned opcode) {
    reset();
    request(true); advanceToStream();
    request(false);
    bool lost = false;
    for (unsigned i = 0; i < 128 && capture.active(); ++i) {
        if (!pending.empty()) {
            const auto r = pop();
            if (r.opcode == AR_OP_READ) respond(r, 100, 200);
            else if (!lost && r.opcode == opcode) {
                lost = true;
                step(muyuaudio::kAnswerTimeoutMs);
                continue;
            } else ack(r);
        }
        step();
    }
    assert(lost && !capture.active() && pending.empty());
    const auto &residue = opcode == AR_OP_PRM_RELEASE ? capture.clocksLeft : capture.graphLeft;
    assert(residue.uncertain());
    assert((residue.handle != 0) == (opcode == AR_OP_MEM_UNMAP));
    request(true); step(); step();
    auto refused = pop();
    assert(refused.opcode == opcode);
    ack(refused, 9); // a response alone does not confirm release
    step();
    assert(!capture.active() && residue.uncertain() && onCalls == 1 && pending.empty());
    request(false); request(true); step(); step();
    auto retried = pop();
    assert(retried.opcode == opcode && refused.token != retried.token);
    ack(refused);
    assert(capture.commandPending());
    ack(retried);
    step();
    assert(!residue.uncertain());
    advanceToStream();
    request(false);
    bool injected = false;
    for (unsigned i = 0; i < 128 && capture.active(); ++i) {
        if (!pending.empty()) {
            const auto r = pop();
            if (r.opcode == AR_OP_READ) respond(r, 1, 2);
            else {
                if (r.opcode == opcode && !injected) {
                    injected = true;
                    ack(retried);
                    assert(capture.commandPending());
                }
                ack(r);
            }
        }
        step();
    }
    assert(injected && !capture.active() && !residue.uncertain() && onCalls == offCalls);
}

void testLostMap() {
    reset();
    request(true);
    Request lost{};
    for (unsigned i = 0; i < 80; ++i) {
        step();
        if (pending.empty()) continue;
        const auto r = pop();
        if (r.opcode == AR_OP_MEM_MAP) { lost = r; break; }
        ack(r);
    }
    assert(lost.opcode == AR_OP_MEM_MAP);
    step(muyuaudio::kAnswerTimeoutMs);
    drain();
    assert(capture.graphLeft.unknownMapping && onCalls == 1 && offCalls == 1);
    request(false); request(true); step();
    ack(lost);
    step();
    assert(!capture.active() && pending.empty() && capture.graphLeft.unknownMapping);
    capture.reconnect();
    advanceToStream();
    assert(onCalls == 2 && !capture.graphLeft.uncertain());
    request(false); drain();
}

void testLinkChange() {
    // The ADSP owner can report Lost and Back in the *same* turn. No PRM
    // RELEASE from the dead graph may tear down the replacement DSP's votes.
    for (auto phase : {Capture::ClockUp, Capture::HardwareOn, Capture::Graph,
                       Capture::HardwareOff, Capture::ClockDown}) {
        reset();
        request(true);
        if (phase == Capture::ClockUp || phase == Capture::HardwareOn) {
            for (unsigned i = 0; capture.phase != phase && i < 16; ++i) {
                step();
                if (!pending.empty()) ack(pop());
            }
            if (phase == Capture::ClockUp) step(); // first PRM request is in flight
        } else {
            advanceToStream();
            respond(pop(), 222, -111);
            assert(capture.frames == 240);
            if (phase != Capture::Graph) {
                request(false);
                for (unsigned i = 0; capture.phase != phase && i < 64; ++i) {
                    if (!pending.empty()) {
                        const auto r = pop();
                        if (r.opcode == AR_OP_READ) respond(r, 0, 0);
                        else ack(r);
                    }
                    step();
                }
                request(true);
            }
        }
        assert(capture.phase == phase);
        const auto old = pending;
        pending.clear();
        const auto powered = onCalls;
        capture.disconnect(true);
        int16_t sample[2]{};
        assert(capture.popLocked(sample, 1) == 0);
        capture.reconnect();
        for (unsigned i = 0; i < 16 && capture.active(); ++i) {
            step();
            assert(pending.empty() && onCalls == powered);
        }
        assert(!capture.active() && onCalls == offCalls);
        advanceToStream();
        for (auto r : old) {
            if (r.opcode == AR_OP_READ) respond(r, -13, 42);
            else ack(r);
        }
        assert(!capture.frames && capture.pump.in_flight == 4);
        respond(pop(), 123, 456);
        assert(capture.popLocked(sample, 1) == 1 && sample[0] == 123 && sample[1] == 456);
        request(false); drain();
        assert(onCalls == offCalls);
    }
}
} // namespace

int main(int argc, char **argv) {
    if (argc > 3) return 2;
    testStereoMeter();
    testMicWindow();
    testPartialReadEvidence();
    testIsolation(argc > 2 ? argv[2] : nullptr);
    testDelivery();
    testReaderBoundaries();
    testEchoTap();
    testEarlyCapture(argc >= 2 ? argv[1] : nullptr);
    testRecycledRead();
    testIndependentReaders();
    testCompletionValidation();
    testBackpressure();
    testCleanup(AR_OP_GRAPH_CLOSE);
    testCleanup(AR_OP_MEM_UNMAP);
    testCleanup(AR_OP_PRM_RELEASE);
    testLostMap();
    testLinkChange();
    puts("capture_worker_host: stereo, expiry, stale reads, backpressure, lost MAP, CLOSE/UNMAP and PRM retry passed");
}
