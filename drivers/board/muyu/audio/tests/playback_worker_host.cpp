// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run the real playback worker, codecs, async job queue and renderer. The host
// stands in for hardware, the scheduler, GLINK and the outer StartIO callback.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>
#include "AudioRecovery.h"
#include "MuyuAudio.h"
#include "PlaybackAmpPolicy.h"
#include "PlaybackQuality.h"
#include "echo_fixture.h"
#include "output/AudioPcm.h"
#include "reach/PianoGpr.h"

namespace {
TestEcho gEcho{};
uint64_t clockMs;
uint64_t wallOffset, cpuOffset;
bool measure;
uint64_t nowMs() { return clockMs; }
uint64_t nowUs(void *) { return clockMs * 1000; }
uint64_t mach_absolute_time() {
    if (measure) wallOffset += 42000;
    return clockMs * 1000000 + wallOffset;
}
uint64_t thread_get_runtime_self() {
    if (measure) cpuOffset += 18000;
    return clockMs * 1000000 + cpuOffset;
}
void nanoseconds_to_absolutetime(uint64_t t, uint64_t *out) { *out = t; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *out) { *out = t; }
void sleepUs(void *, uint32_t) {}
struct IOLock { bool held; } coreLock{}, ampLock{};
IOLock *gAudioLock = &coreLock;
IOLock *IOLockAlloc() { return &ampLock; }
void IOLockFree(IOLock *l) { assert(!l->held); }
void IOLockLock(IOLock *l) { assert(!l->held); l->held = true; }
void IOLockUnlock(IOLock *l) { assert(l->held); l->held = false; }
using thread_call_param_t = void *;
struct Call { void (*fn)(void *, void *); void *ctx; bool scheduled; } job{};
using thread_call_t = Call *;
enum { THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE };
Call *thread_call_allocate_with_options(void (*fn)(void *, void *), void *ctx, int, int) {
    job = {fn, ctx, false};
    return &job;
}
void thread_call_cancel_wait(Call *c) { c->scheduled = false; }
void thread_call_enter(Call *c) { c->scheduled = true; }
void thread_call_free(Call *) { job = {}; }
struct Window { uint32_t regs[4]; uint8_t *va; };
bool mapWindow(Window &w, uint64_t, uint64_t) { w.va = reinterpret_cast<uint8_t *>(w.regs); return true; }
void unmapWindow(Window &w) { w = {}; }
uint32_t rd(Window &w, unsigned off) { assert(w.va && off / 4096 < 4); return w.regs[off / 4096]; }
void wr(Window &w, unsigned off, uint32_t v) { assert(w.va && off / 4096 < 4); w.regs[off / 4096] = v; }
struct Registry {
    std::map<std::string, uint64_t> fields;
    std::vector<uint8_t> history;
    bool complete = false;
    void setProperty(const char *key, uint64_t value, unsigned bits) {
        assert(bits == 64 || (bits == 32 && value <= UINT32_MAX));
        fields[key] = value;
    }
    void setProperty(const char *key, bool flag) {
        if (!strcmp(key, "PlaybackLastComplete")) complete = flag;
    }
    void setProperty(const char *key, const void *data, unsigned bytes) {
        assert(!strcmp(key,"PlaybackLastTimingV1") && bytes <= 128 * 16 && bytes % 16 == 0);
        auto *p = static_cast<const uint8_t *>(data);
        history.assign(p, p + bytes);
    }
    void removeProperty(const char *key) {
        assert(!strcmp(key, "PlaybackLastTimingV1"));
        history.clear();
    }
    void save(const char *path) const {
        FILE *f = std::fopen(path,"w");
        assert(f);
        for (const auto &[key,value] : fields)
            std::fprintf(f,"%s %llu\n",key.c_str(),static_cast<unsigned long long>(value));
        std::fprintf(f, "PlaybackLastComplete %d\nPlaybackLastTimingV1 ", int(complete));
        for (auto byte : history) std::fprintf(f, "%02x", unsigned(byte));
        std::fprintf(f, "\n");
        assert(std::fclose(f) == 0);
    }
} registry;
Registry *audioOwner() { return &registry; }
struct Config { bool coreAudio = true, slotTest = false, tone = false, play = false; } gCfg;
struct Audio { bool ready; } gAudio;
enum { MUYU_ADSP_SMP2P_FATAL = 1, QcomGlinkOk = 0, QcomGlinkAgain = 1 };
constexpr bool kOSBooleanTrue = true, kOSBooleanFalse = false;
void say(const char *, ...) {}
void wakeAudio() {}
void audioReady(unsigned mask) { assert(mask == 1); }
bool audioStopping() { return false; }
bool broken, fatal;
bool linkBroken() { return broken; }
bool pmicUp() { return true; }
unsigned slaveBits() { return fatal ? MUYU_ADSP_SMP2P_FATAL : 0; }
namespace muyupcm {
constexpr unsigned pcmDirectionBytes = 32768, pcmBytes = 65536, pcmIova = 0x10000000;
alignas(64) uint8_t dma[pcmDirectionBytes];
bool preparePcmWindow() { return true; }
void *pcmAt(unsigned off) { assert(off < sizeof dma); return dma + off; }
void dmaClean(void *p, unsigned n) {
    auto *d = static_cast<uint8_t *>(p);
    assert(d >= dma && d + n <= dma + sizeof dma);
}
}
} // namespace

namespace muyuaudio {
using Delay = void (*)(void *, uint32_t);
struct AmpBus {
    volatile uint32_t *base, *reset[4];
    bool probe(Survey &s, Delay, bool, bool) { s.matched = 15; return true; }
};
struct PlaybackAmps {
    enum class HealthResult { Ok, BusError, StatusGlitch, HardFault };
    AmpBus bus;
    Survey ids;
    unsigned failedChannel, failedRegister;
    uint16_t status[4], temp[4];
    bool audible;
    bool preset(Delay, uint16_t, unsigned) { return true; }
    bool powerMuted(Delay) { audible = false; return true; }
    bool muteOnly() { audible = false; return true; }
    bool unmute() { audible = true; return true; }
    unsigned writes = 0;
    bool failAtten = false, preflightError = false;
    bool setAtten(uint16_t, bool *uncertain = nullptr) {
        ++writes;
        if (uncertain) *uncertain = failAtten;
        return !failAtten && !preflightError;
    }
    bool recover(Delay, uint16_t, unsigned, bool *) { return true; }
    bool healthy() { return true; }
    HealthResult checkHealth() { return HealthResult::Ok; }
    void shutdown() { audible = false; }
};
}

namespace {
struct Request { uint32_t op, token, source, dest, low, high, handle; };
std::deque<Request> pending;
Request attempted;
int rc;
bool blockMap;
int sendAudio(const uint8_t *p, unsigned n) {
    assert(!coreLock.held && !ampLock.held);
    GprPacket g{};
    assert(gpr_decode(p, n, &g) == GprOk);
    Request r{g.opcode, g.token, g.src_port, g.dst_port, 0, 0, 0};
    if (r.op == AR_OP_WRITE) {
        assert(g.payload_bytes == 44);
        uint32_t w[3]; std::memcpy(w, g.payload, sizeof w);
        r.low = w[0]; r.high = w[1]; r.handle = w[2];
    }
    attempted = r;
    if (blockMap && r.op == AR_OP_MEM_MAP) return QcomGlinkAgain;
    if (rc) return rc;
    pending.push_back(r);
    return QcomGlinkOk;
}
#include "backend/MuyuPlayback.inc"

struct Sink {
    unsigned ready = 0, pulls = 0, failed = 0;
    uint64_t anchor = 0;
    PianoOutputSink output() {
        return {this, [](void *c, uint64_t t) {
            Sink &s = *static_cast<Sink *>(c);
            assert(!coreLock.held && playback.amps.audible && t && t <= mach_absolute_time());
            ++s.ready; s.anchor = t;
        }, [](void *c, int bad) {
            assert(!coreLock.held && bad);
            ++static_cast<Sink *>(c)->failed;
        }, [](void *c, int16_t *dst, uint32_t n, uint64_t t) -> uint32_t {
            Sink &s = *static_cast<Sink *>(c);
            assert(!coreLock.held && s.ready && n == 480 && t >= s.anchor);
            ++s.pulls;
            for (unsigned i = 0; i < n * 2; ++i) dst[i] = 500;
            return n;
        }};
    }
};

void start(Sink &s) {
    playback.outputSink = s.output();
    playback.requestedSink = playback.outputSink;
    ++playback.playbackEpoch;
    playback.requested = true;
}
void reset(Sink &s) {
    gEcho.arm(false);
    gEcho.reset();
    gEcho.stats={};
    playback.destroyAmpWorker();
    playback = {};
    registry = {};
    wallOffset = cpuOffset = 0;
    measure = false;
    pending.clear();
    clockMs = 1000;
    rc = 0;
    blockMap = broken = fatal = false;
    // The hardware survey / ACF bank boundary is assumed qualified here.
    playback.coreReady = gAudio.ready = true;
    playback.periodTicks = 10000000;
    assert(playback.initAmpWorker());
    start(s);
}
void tick(unsigned ms = 1) {
    clockMs += ms;
    if (job.scheduled) { job.scheduled = false; job.fn(job.ctx, nullptr); }
    playback.tickCore();
    assert(!coreLock.held && !ampLock.held);
}
Request pop() {
    assert(!pending.empty());
    const auto r = pending.front(); pending.pop_front();
    return r;
}
void answer(Request r, uint32_t status = 0) {
    GprPacket g{};
    g.src_domain = GPR_DOMAIN_ADSP; g.dst_domain = GPR_DOMAIN_APPS;
    g.src_port = r.dest; g.dst_port = r.source; g.token = r.token;
    g.opcode = GPR_OP_BASIC_RESULT;
    uint32_t words[4] = {r.op, status};
    unsigned count = 2;
    if (r.op == AR_OP_WRITE) {
        g.opcode = AR_OP_WRITE_DONE;
        words[0] = r.low; words[1] = r.high; words[2] = r.handle; words[3] = status; count = 4;
    } else if (r.op == AR_OP_MEM_MAP && !status) {
        g.opcode = AR_OP_MEM_MAP_DONE; words[0] = 0x1234; count = 1;
    } else if (r.op == AR_OP_PRM_REQUEST || r.op == AR_OP_PRM_RELEASE) {
        g.opcode = r.op == AR_OP_PRM_REQUEST ? AR_OP_PRM_REQUEST_DONE : AR_OP_PRM_RELEASE_DONE;
        words[0] = status; count = 1;
    }
    uint8_t bytes[GPR_MAX_PACKET]{};
    const unsigned n = gpr_encode(bytes, sizeof bytes, &g, words, 4 * count);
    assert(n);
    playback.receive(bytes, n, mach_absolute_time());
}
void stream() {
    for (unsigned i = 0; i < 100 && !playback.streaming; ++i) {
        if (!pending.empty()) answer(pop());
        tick();
    }
    assert(playback.streaming && pending.size() == 4 && playback.pcm.in_flight == 4);
}
void closeGraph(bool rejectUnmap = false) {
    for (unsigned i = 0; i < 100 && playback.running; ++i) {
        while (!pending.empty()) {
            auto r = pop();
            answer(r, rejectUnmap && r.op == AR_OP_MEM_UNMAP ? 9 : 0);
        }
        tick();
    }
    assert(!playback.running && !playback.amps.audible && pending.empty());
}
void activationAndWrap() {
    Sink a, b; reset(a);
    tick();
    const auto oldCmd = pop();
    answer(oldCmd);
    stream();
    const auto old = pending.front();
    for (unsigned i = 1; i <= 5; ++i) {
        const auto r = pop();
        answer(r);
        if (i == 1) answer(r); // duplicate before reuse
        tick(10);
        if (i <= 4) assert(!a.ready && !a.pulls);
    }
    assert(a.ready == 1 && !a.pulls && playback.pcm.stale == 1);
    assert(pending.back().low == old.low && pending.back().token != old.token);
    answer(old, 1); // slot 0 now belongs to WRITE 9
    assert(playback.pcm.stale == 2 && playback.pcm.in_flight == 4 && !playback.bad);
    answer(pop()); tick(10);
    assert(a.ready == 1 && a.pulls == 1);
    playback.requested = false; closeGraph(true);
    assert(playback.leftovers.uncertain());
    start(b);
    tick();
    assert(playback.cleaning && !pending.empty() && pending.front().op == AR_OP_MEM_UNMAP);
    answer(pop());
    tick();
    assert(!playback.leftovers.uncertain());
    if (pending.empty()) tick();
    const auto active = pop();
    assert(active.op == oldCmd.op && active.token != oldCmd.token);
    answer(oldCmd, 1);
    assert(playback.seq.state == ArSeqWaiting && playback.seq.pending_token == active.token);
    answer(active);
    stream();
    answer(old);
    assert(playback.pcm.stale == 1 && !playback.pcm.returned && !b.ready);
    playback.requested = false; closeGraph();
}

void blockedAndReopened() {
    Sink a, b; reset(a);
    stream();
    for (int i = 0; i < 3; ++i) { answer(pop()); tick(10); }
    answer(pop());
    rc = QcomGlinkAgain;
    tick();
    assert(playback.bytes && pending.size() == 3 && playback.pcm.in_flight == 4);
    // WRITE 8 is staged but not sent. An unsolicited completion must not
    // retire it. Unmute completes just as a new StartIO cookie takes over.
    assert(job.scheduled && attempted.op == AR_OP_WRITE);
    const auto staged = attempted.token;
    answer(attempted);
    assert(playback.pcm.in_flight == 4 && playback.pcm.returned == 4 && playback.pcm.stale == 1);
    playback.requested = false;
    start(b);
    rc = 0;
    tick();
    assert(!playback.bytes && pending.size() == 3 && playback.pcm.in_flight == 3);
    assert(playback.graphSink.context == &a);
    closeGraph();
    assert(!b.failed && !b.ready && !a.ready);
    stream();
    assert(playback.graphSink.context == &b && pending.front().token != staged);
    playback.requested = false; closeGraph();
}

void mapTimeout() {
    // Compare a MAP that GLINK refused with an accepted MAP whose reply
    // never arrived. Only the latter must block reuse until DSP reconnect.
    for (bool accepted : {false, true}) {
        Sink a, b; reset(a);
        blockMap = !accepted;
        for (unsigned i = 0; i < 80; ++i) {
            tick();
            if (playback.seq.state == ArSeqWaiting && playback.seq.pending_opcode == AR_OP_MEM_MAP) break;
            if (!pending.empty()) answer(pop());
        }
        assert(playback.seq.pending_opcode == AR_OP_MEM_MAP && pending.size() == unsigned(accepted));
        const auto late = attempted;
        if (accepted) assert(pop().token == late.token);
        else {
            answer(late);
            assert(playback.seq.state == ArSeqWaiting && !playback.seq.handle && playback.bytes);
        }
        tick(5001);
        blockMap = false;
        closeGraph();
        assert(a.failed == 1 && playback.leftovers.unknownMapping == accepted);
        start(b);
        if (accepted) {
            answer(late);
            tick();
            assert(!playback.running && pending.empty() && b.failed == 1 && !b.ready);
            playback.onDspBack();
        }
        stream();
        if (accepted) answer(late);
        assert(playback.pcm.in_flight == 4 && !playback.bad);
        playback.requested = false;
        closeGraph();
    }
}

void linkOutage() {
    Sink a;
    reset(a);
    stream();
    for (unsigned i = 0; i < 7; ++i) { answer(pop()); tick(10); }
    const auto anchor = a.anchor;
    assert(a.ready == 1 && a.pulls && !a.failed);
    const auto late = pop();
    pending.clear();
    playback.onDspLost();
    broken = true;
    gAudio.ready = false;
    closeGraph();
    assert(playback.midStreamRestarts == 1);
    // Neither deasserting a fatal flag nor seeing link-up before SPF_READY
    // may trigger stale graph requests or burn all three retries.
    broken = false;
    for (int i = 0; i < 64; ++i) {
        if (i == 16) gAudio.ready = true;  // old cached ready while waiting for link cycle
        if (i == 32) { gAudio.ready = false; playback.onDspBack(); }
        tick(100);
        assert(!playback.running && pending.empty() && !a.failed && playback.midStreamRestarts == 1);
        assert(!playback.nextDeadline(clockMs));
    }
    gAudio.ready = true;
    assert(playback.nextDeadline(clockMs));
    stream();
    answer(late, 42);
    assert(playback.pcm.stale == 1 && !playback.bad);
    for (int i = 0; i < 7; ++i) { answer(pop()); tick(10); }
    assert(a.ready == 2 && !a.failed && a.anchor > anchor);
    playback.requested = false;
    closeGraph();

    // Local cancellation while MAP is only staged must not quarantine
    // the buffer as if the DSP had acquired a mapping.
    Sink b;
    reset(b);
    blockMap = true;
    for (unsigned i = 0; i < 80; ++i) {
        tick();
        if (playback.bytes) break;
        if (!pending.empty()) answer(pop());
    }
    assert(playback.bytes && attempted.op == AR_OP_MEM_MAP && pending.empty());
    playback.abortGraph(ArSeqErrAbort, 0);
    playback.requested = false;
    closeGraph();
    assert(!playback.leftovers.uncertain() && !b.ready);
}

void failures() {
    enum Fault { Block, Reject, Timeout, NotReady, LinkLoss, Fatal, BadReply };
    for (auto fault : {Block, Reject, Timeout, NotReady, LinkLoss, Fatal, BadReply}) {
        Sink a, b; reset(a);
        if (fault == Block || fault == Reject) {
            rc = fault == Block ? QcomGlinkAgain : -1;
            tick();
            if (fault == Block) { assert(playback.bytes && pending.empty()); tick(5001); }
        } else {
            stream();
            if (fault == Timeout) {
                answer(pop()); rc = QcomGlinkAgain; tick();
                assert(playback.bytes);
                pending.clear();
                tick(501);
            } else {
                // Between the fourth WRITE_DONE and the async unmute callback.
                for (int i = 0; i < 4; ++i) { answer(pop()); tick(10); }
                assert(job.scheduled && !a.ready);
                if (fault == BadReply) answer(pop(), 1);
                else pending.clear();
                gAudio.ready = fault != NotReady;
                broken = fault == LinkLoss;
                fatal = fault == Fatal;
                tick();
            }
        }
        rc = 0;
        closeGraph();
        assert(a.failed == 1 && !a.ready && !a.pulls && !playback.leftovers.uncertain());
        assert(!registry.complete && registry.history.empty());
        if (!gAudio.ready || broken || fatal) {
            gAudio.ready = true; broken = fatal = false;
            playback.onDspBack();
        }
        tick();
        assert(!playback.running && !playback.midStreamRestarts);
        start(b); stream();
        playback.requested = false; closeGraph();
    }
}

void attenuationOwnership() {
    Sink a;
    reset(a);
    gEcho.arm(true);
    stream();
    for (unsigned i=0;i<9;++i) { answer(pop()); tick(10); }
    assert(a.ready && playback.amps.audible);
    const auto original=playback.appliedAtten;
    const auto applied = [] { return registry.fields.at("PlaybackAudioAttenApplied"); };
    assert(applied()==original);
    playback.targetAtten=0x60;
    playback.attenDirty=true;
    playback.tickCore();
    assert(job.scheduled && playback.ampQueue.isBusy(muyuaudio::AmpJobKind::SetAtten));
    playback.targetAtten=original;
    playback.tickCore(); // do not run the amp thread yet
    assert(playback.attenDirty && playback.appliedAtten==original);
    tick();
    assert(playback.appliedAtten==0x60 && playback.attenDirty && job.scheduled);
    assert(applied()==0x60);
    tick();
    assert(!playback.attenDirty && playback.appliedAtten==original && playback.amps.writes==2);
    assert(applied()==original);
    playback.enqueueAmpJob(muyuaudio::AmpJobKind::Recover,original,0);
    for (const auto &s : playback.echoSlot) assert(!s.ticket);
    assert(!playback.ampsVerified);
    tick();
    assert(playback.recheckAtten && job.scheduled && !applied());
    tick();
    assert(!playback.recheckAtten && playback.amps.writes==3 && applied()==original && playback.ampsVerified);
    playback.amps.preflightError=true;
    playback.targetAtten=0x40;
    playback.attenDirty=true;
    playback.tickCore();
    tick();
    assert(playback.attenRetryAt>clockMs && playback.attenDirty && applied()==original);
    playback.amps.preflightError=false;
    playback.amps.failAtten=true;
    tick(unsigned(playback.attenRetryAt-clockMs));
    tick();
    assert(playback.seq.error==ArSeqErrLocal && !playback.streaming && playback.appliedAtten==original);
    assert(!applied());
    playback.requested=false;
    closeGraph();
    assert(!registry.complete);
}

void echoAndProfileBoundary() {
    Sink a;
    reset(a);
    playback.selectO81=true;
    playback.eqEnabled=true;
    gEcho.arm(true);
    stream();
    playback.selectO81=false; // change request is latched only on the next open
    assert(playback.speakerEq.o81);
    for (unsigned i=0;i<9;++i) { answer(pop()); tick(10); }
    assert(a.pulls==4 && !gEcho.stats.referenceFrames);
    const auto first=pop();
    answer(first);
    assert(gEcho.stats.referenceFrames==480);
    answer(first);
    assert(gEcho.stats.referenceFrames==480 && playback.pcm.stale);
    tick(10);
    const auto old=gEcho.ticket();
    gEcho.arm(true,true);
    assert(old!=gEcho.ticket());
    for(unsigned i=0;i<4;++i) { answer(pop()); tick(10); }
    assert(gEcho.stats.referenceFrames==480);
    answer(pop()); tick(10);
    assert(gEcho.stats.referenceFrames==960);
    clockMs+=100;
    answer(pop()); tick(1);
    assert(gEcho.stats.referenceFrames==960 && gEcho.stats.resets>=2);
    playback.requested=false;
    closeGraph();
    assert(registry.fields.at("PlaybackLastO81EqFrames")==a.pulls*480u && a.pulls);
    start(a); stream();
    assert(!playback.speakerEq.o81);
    playback.requested=false;
    closeGraph();
    gEcho.arm(false);
}

void qualitySnapshot(bool wide, const char *path, bool profile = false) {
    Sink a;
    reset(a);
    assert(!playback.highPrecision && !playback.eqEnabled && !playback.selectO81);
    // A profile request and the precision switch must not opt into EQ or echo.
    playback.selectO81 = profile;
    playback.highPrecision = wide;
    measure = true; // fixed simulated times for serialization, not a benchmark
    stream();
    for (unsigned i = 0; i < 205; ++i) {
        answer(pop());
        tick(10);
    }
    assert(a.pulls == 200);
    assert(playback.speakerEq.o81 == profile);
    assert(!(gEcho.ticket() & 1u) && !gEcho.stats.referenceFrames);
    playback.requested = false;
    closeGraph();
    assert(registry.complete && registry.history.size() == 128u * 16u);
    const auto &stats = registry.fields;
    assert(stats.at("PlaybackLastMeasuredPeriods") == a.pulls);
    assert(stats.at("PlaybackLastMeasuredFrames") == 96000);
    assert(!stats.at("PlaybackLastEqFrames") && !stats.at("PlaybackLastO81EqFrames"));
    assert(stats.at("PlaybackLastHighPrecisionFrames") == (wide ? 96000 : 0));
    assert(!stats.at("PlaybackLastEqSoftClipSamples") && !stats.at("PlaybackLastMissingFrames"));
    assert(stats.at("PlaybackLastRenderCpuTotalNs") == 18000 * a.pulls);
    assert(stats.at("PlaybackLastRenderWallTotalNs") == 42000 * a.pulls);
    if (path) registry.save(path);
}
} // namespace
int main(int argc, char **argv) {
    assert(argc == 1 || argc == 3);
    activationAndWrap();
    blockedAndReopened();
    failures();
    mapTimeout();
    linkOutage();
    attenuationOwnership();
    echoAndProfileBoundary();
    qualitySnapshot(false, nullptr, true);
    qualitySnapshot(true, nullptr, true);
    qualitySnapshot(false, argc == 3 ? argv[1] : nullptr);
    qualitySnapshot(true, argc == 3 ? argv[2] : nullptr);
    playback.destroyAmpWorker();
    std::puts("playback_worker_host: real playback worker, GPR, epoch/slot reuse and recovery PASS");
}
