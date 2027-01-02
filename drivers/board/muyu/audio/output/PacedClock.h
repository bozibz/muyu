// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace muyuaudio {

// Serialized by PianoAudioDevice::lock. A sink is copied by value by the
// transport. Its opaque context is a number, never an object pointer. An
// expired context cannot access the ring after StopIO, timeout or restart.
struct PacedSession {
    uintptr_t sequence = 0;
    uint64_t lastAnchor = 0;
    bool live = false, ready = false;

    bool begin() {
        if (live || sequence == UINTPTR_MAX) return false; // never reuse an ID
        ++sequence;
        live = true;
        ready = false;
        lastAnchor = 0;
        return true;
    }
    void end() { live = ready = false; }
    void *context() const { return live ? reinterpret_cast<void *>(sequence) : nullptr; }
    bool matches(void *token) const {
        return live && token && reinterpret_cast<uintptr_t>(token) == sequence;
    }

    // One initial ready, then strictly newer anchors for real mid-stream
    // recoveries. A repeated callback must not erase the ring or bump its seed.
    bool acceptReady(void *token, uint64_t anchor, bool starting, bool running) {
        if (!matches(token)) return false;
        if (ready ? (starting || !running || anchor <= lastAnchor) : !starting) return false;
        lastAnchor = anchor;
        ready = true;
        return true;
    }
    bool failStart(void *token) {
        if (!matches(token) || ready) return false;
        end();
        return true;
    }
    bool canPull(void *token) const { return ready && matches(token); }
};

// IOAudio2's zero timestamp is published only on ring boundaries. The DSP
// may complete several periods in one interrupt, so repeated or stale
// completion times must not drag the next anchor backwards.
struct PacedClock {
    uint64_t sample = 0, host = 0, lastCompletion = 0;
    int64_t minimum = 0;
    bool measured = false;

    void start(uint64_t now) {
        sample = 0;
        host = lastCompletion = now;
        minimum = 0;
        measured = false;
    }

    // elapsedTicks covers exactly [sample, done). Take one quarter of the
    // minimum observed offset, bounded by the device's existing step limit.
    bool observe(uint64_t done, uint64_t completion, uint64_t elapsedTicks,
                 uint32_t ringFrames, uint64_t ringTicks, uint64_t limitTicks) {
        if (done <= sample || !ringFrames || !ringTicks || limitTicks >= ringTicks ||
            limitTicks > INT64_MAX) return false;
        if (completion > lastCompletion && completion >= host &&
            elapsedTicks <= INT64_MAX && completion - host <= INT64_MAX) {
            const int64_t offset = int64_t(completion - host) - int64_t(elapsedTicks);
            if (!measured || offset < minimum) minimum = offset;
            measured = true;
            lastCompletion = completion;
        }
        const uint64_t wraps = (done - sample) / ringFrames;
        if (!wraps || wraps > (UINT64_MAX - host) / ringTicks) return false;
        const uint64_t nominal = host + wraps * ringTicks;
        int64_t adjust = measured ? minimum / 4 : 0;
        const int64_t cap = int64_t(limitTicks);
        if (adjust > cap) adjust = cap;
        if (adjust < -cap) adjust = -cap;
        if (adjust > 0 && uint64_t(adjust) > UINT64_MAX - nominal) return false;
        host = adjust < 0 ? nominal - uint64_t(-adjust) : nominal + uint64_t(adjust);
        sample += wraps * ringFrames;
        minimum = 0;
        measured = false;
        return true;
    }
};

} // namespace muyuaudio
