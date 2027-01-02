// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-software DisplayPort Audio scaffolding for Xiaomi Pad 7 Pro (muyu, SM8635).
// Ported from erhai 8005fdf1 / 0e573eb4 / 9d0a0b31 (BSD-2-Clause-Patent).
//
// Hardware gate: live DP audio remains OFF by default (kDpAudioLiveEnabled = false).
// SM8635 ADSP DISPLAY_PORT_RX_0 topology IDs, DP audio infoframe/SDP registers, and
// LPASS-to-DP audio bridge wiring 待对照 muyu 实时 FDT/厂商模块核实.
#pragma once
#include <stdint.h>
#include <string.h>
#include "output/AudioPcm.h"
#include "reach/PianoAudioReach.h"

namespace muyuaudio {

// Hardware gate: strictly OFF on SM8635 until live FDT/vendor module verification completes.
constexpr bool kDpAudioLiveEnabled = false;

constexpr uint32_t kDpAudioSampleRate = 48000u;
constexpr uint16_t kDpAudioBitsPerSample = 24u;
constexpr uint16_t kDpAudioContainerBits = 32u;
constexpr uint16_t kDpAudioChannels = 2u;

inline ArFormat dpAudioDefaultFormat() {
    ArFormat f{};
    f.rate = kDpAudioSampleRate;
    f.bits = kDpAudioBitsPerSample;
    f.channels = kDpAudioChannels;
    return f;
}

// Convert macOS HAL external-display 24-bit-in-high-32 (left-justified S32) stereo frames
// into AudioReach DISPLAY_PORT_RX_0 24-bit-in-low-32 (right-justified S24_LE in 32-bit container).
inline void muyu_dp_pack_hi24_to_lo24(int32_t *dst, const int32_t *src, unsigned samples) {
    if (!dst || !src) return;
    for (unsigned i = 0; i < samples; ++i) {
        dst[i] = src[i] >> 8;
    }
}

// Convert S16 stereo frames into 24-bit-in-low-32 container samples for AudioReach DP sink tests.
inline void muyu_dp_pack_s16_to_lo24(int32_t *dst, const int16_t *src, unsigned samples) {
    if (!dst || !src) return;
    for (unsigned i = 0; i < samples; ++i) {
        dst[i] = int32_t(src[i]) << 8;
    }
}

enum class DpAudioPhase : uint8_t {
    Detached = 0,
    AttachedIdle = 1,
    StartingLink = 2,
    GraphRunning = 3,
    StoppingGraph = 4,
};

// Pure-software DP audio lifecycle & routing state machine (erhai 0e573eb4 + 9d0a0b31).
// Enforces:
//   - Live DP audio stays fail-closed when liveGateEnabled == false (default kDpAudioLiveEnabled).
//   - Plug/unplug increments display.generation and publishes a fresh timestamp seed on rebuild.
//   - Link loss (sleep, mode switch, unplug) stops the DSP graph BEFORE releasing link sound.
struct DpAudioScaffold {
    bool liveGateEnabled = kDpAudioLiveEnabled;
    bool displayPresent = false;
    bool linkAudioGranted = false;
    bool streamRequested = false;
    DpAudioPhase phase = DpAudioPhase::Detached;
    PianoPcmDisplay display{};
    uint32_t timestampSeed = 0u;
    uint32_t linkAcquireCount = 0u;
    uint32_t linkReleaseCount = 0u;
    uint32_t graphStartCount = 0u;
    uint32_t graphCloseCount = 0u;

    bool canStartLiveStream() const {
        return liveGateEnabled && displayPresent && streamRequested && phase == DpAudioPhase::AttachedIdle;
    }

    // Record a display attach with EDID identity metadata. Returns true if a new endpoint generation started.
    bool onDisplayPlug(uint16_t product, uint32_t edidSn, const char *vendor, const char *name) {
        displayPresent = true;
        ++display.generation;
        display.product = product;
        display.edid_sn = edidSn;
        memset(display.vendor, 0, sizeof(display.vendor));
        memset(display.name, 0, sizeof(display.name));
        if (vendor) {
            for (unsigned i = 0; i < 3u && vendor[i]; ++i) display.vendor[i] = vendor[i];
        }
        if (name) {
            for (unsigned i = 0; i < 13u && name[i]; ++i) display.name[i] = name[i];
        }
        if (phase == DpAudioPhase::Detached) {
            phase = DpAudioPhase::AttachedIdle;
        }
        return true;
    }

    // Request stream start: fails closed unless liveGateEnabled == true (default OFF).
    // When gated ON in offline tests, transitions AttachedIdle -> StartingLink (asks DP for link sound first).
    bool requestStream(bool on) {
        streamRequested = on;
        if (!on) {
            if (phase == DpAudioPhase::GraphRunning) {
                phase = DpAudioPhase::StoppingGraph;
                return true;
            }
            if (phase == DpAudioPhase::StartingLink) {
                phase = displayPresent ? DpAudioPhase::AttachedIdle : DpAudioPhase::Detached;
                return true;
            }
            return false;
        }
        if (!canStartLiveStream()) return false;
        phase = DpAudioPhase::StartingLink;
        ++linkAcquireCount;
        return true;
    }

    // DP controller confirmed link audio is carrying sound -> DSP graph may now open & start.
    bool onLinkAudioGranted(bool ok) {
        if (phase != DpAudioPhase::StartingLink) return false;
        if (!ok || !liveGateEnabled || !displayPresent || !streamRequested) {
            linkAudioGranted = false;
            phase = displayPresent ? DpAudioPhase::AttachedIdle : DpAudioPhase::Detached;
            return false;
        }
        linkAudioGranted = true;
        phase = DpAudioPhase::GraphRunning;
        ++graphStartCount;
        ++timestampSeed; // New timestamp seed on every rebuilt/restarted stream (erhai 0e573eb4)
        return true;
    }

    // Link going down (unplug, sleep, or mode change): must close DSP graph BEFORE releasing link sound.
    // Returns true if caller must wait for onGraphClosed() before tearing down the DP link.
    bool onLinkGoingDown(bool unplugged) {
        if (unplugged) {
            displayPresent = false;
            streamRequested = false;
        }
        if (phase == DpAudioPhase::GraphRunning) {
            phase = DpAudioPhase::StoppingGraph;
            return true;
        }
        if (phase == DpAudioPhase::StoppingGraph) {
            return true;
        }
        if (linkAudioGranted) {
            linkAudioGranted = false;
            ++linkReleaseCount;
        }
        phase = displayPresent ? DpAudioPhase::AttachedIdle : DpAudioPhase::Detached;
        return false;
    }

    // DSP graph has closed: now safe to release DP link sound.
    void onGraphClosed() {
        if (phase != DpAudioPhase::StoppingGraph && phase != DpAudioPhase::GraphRunning) return;
        ++graphCloseCount;
        if (linkAudioGranted) {
            linkAudioGranted = false;
            ++linkReleaseCount;
        }
        phase = displayPresent ? DpAudioPhase::AttachedIdle : DpAudioPhase::Detached;
    }
};

}  // namespace muyuaudio
