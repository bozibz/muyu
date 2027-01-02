// SPDX-License-Identifier: BSD-2-Clause-Patent
// AudioReach DSP session and graph recovery state (host-tested).
// A failure is cleared by the next clean link or next open rather than wedging the boot.
#pragma once
#include <stdint.h>
#include "reach/AudioSequence.h"

namespace muyuaudio {

// Linux audioreach_send_cmd_sync / q6apm_send_cmd_sync wait 5 s for an answer.
constexpr uint64_t kAnswerTimeoutMs = 5000ULL;

struct DspLink {
    bool up = false;
    uint32_t downs = 0;

    bool state(bool nowUp) {
        const bool changed = up != nowUp;
        if (up && !nowUp) ++downs;
        up = nowUp;
        return changed;
    }
};

// Lost: channel went down, or the DSP reported a fatal error (state is gone even if link reads up).
// Back: channel is up with no active fatal error (including first link up at boot).
struct DspSession {
    enum : unsigned { None = 0, Lost = 1, Back = 2 };
    bool down = true;
    bool waitLink = false;  // after a fatal report, require a down->up cycle for a fresh DSP
    bool primed = false;
    uint32_t downs = 0, fatals = 0;

    unsigned observe(const DspLink &link, uint32_t fatalReports, bool fatalNow) {
        if (!primed) {
            primed = true;
            downs = link.downs;
            fatals = fatalReports;
        }
        bool lost = fatalNow;
        if (fatalReports != fatals) {
            fatals = fatalReports;
            waitLink = true;
            lost = true;
        }
        if (link.downs != downs) {
            downs = link.downs;
            waitLink = false;
            lost = true;
        }
        unsigned events = None;
        if (lost && !down) {
            down = true;
            events |= Lost;
        }
        if (down && link.up && !waitLink && !fatalNow) {
            down = false;
            events |= Back;
        }
        return events;
    }
};

// Unlike a best-effort replay of an entire graph, each stream retries only
// unacknowledged releases. A timed-out MAP has no handle to clean up.
struct GraphLeftovers {
    uint32_t undoMask = 0;
    uint32_t handle = 0;
    bool unknownMapping = false;

    bool uncertain() const { return undoMask || unknownMapping; }

    void record(const ArSeq &s) {
        if (s.dsp_down) return; // cleared only by a confirmed reconnect
        undoMask = s.failed_undos;
        unknownMapping = s.unknown_mapping != 0;
        handle = 0;
        for (unsigned i = 0; i < s.count && i < 32 && undoMask; ++i) {
            if ((undoMask & (1u << i)) && s.steps[i].undo_opcode == AR_OP_MEM_UNMAP)
                handle = s.handle;
        }
    }

    void reset() { *this = {}; }
};

// Re-probed at next open after a failed probe, start, or unconfirmed shutdown.
struct Amplifiers {
    bool ready = false;
    bool probeAtOpen() const { return !ready; }
    void probed(bool ok) { ready = ok; }
    void closed(const ArSeq &s) {
        if (s.error == ArSeqErrLocal || s.undo_errors) ready = false;
    }
};

}  // namespace muyuaudio
