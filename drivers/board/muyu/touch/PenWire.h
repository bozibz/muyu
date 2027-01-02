// SPDX-License-Identifier: BSD-2-Clause-Patent
// O81 pen transport. Only the SPI worker issues controller commands or
// dispatches HID. The property callback can only supply bounded force data.
#pragma once
#include "PenSignal.h"
#include "PenPairing.h"

namespace muyutouch::stylus::o81 {

// Local safety limit, not a vendor BLE sampling interval. A lost packet
// must not keep a stroke alive indefinitely during continued panel traffic.
constexpr uint64_t kForceAgeNs = 50000000;
constexpr uint64_t kPanelAgeNs = uint64_t(kPenGoneMs) * 1000000;
constexpr uint64_t kEntryNs = 20000000; // allow intervening finger frames, not isolated spikes
constexpr size_t kForceSize = 24;

inline MuyuPenModel modelFor(unsigned type) {
    // Driver properties 1 and 2 deliberately differ from the C enum 0 and 1.
    return type == 2 ? MUYU_PEN_MODEL_P81C : MUYU_PEN_MODEL_M80P;
}

struct ForceBatch {
    uint64_t releaseNs = 0;
    uint64_t sampleNs = 0;
    uint16_t value = 0;
};

// All accesses are serialized by penCaptureLock. Coalesce consecutive
// nonzero updates but preserve an intervening lift, even on a busy worker.
struct Mailbox {
    uint64_t revision = 1, session = 0, openedNs = 0, lastNs = 0;
    unsigned type = 0;
    ForceBatch pending{};

    void revoke() {
        if (revision != UINT64_MAX) ++revision;
        session = openedNs = lastNs = 0;
        type = 0;
        pending = {};
    }
    bool open(uint64_t ticket, unsigned requested, uint64_t ns) {
        if (session || !ns || ticket != revision || !ticket || ticket == UINT64_MAX ||
            (requested != 1 && requested != 2)) return false;
        openedNs = ns;
        type = requested;
        session = ticket;
        return true;
    }
    bool submit(const uint8_t *data, size_t len, uint64_t now) {
        if (!session || !data || len != kForceSize || memcmp(data,"MPF\1",4) ||
            data[4] != type || data[5] != 5 || loadWord(data+8,8) != session) return false;
        const auto ns = loadWord(data+16,8);
        const uint16_t v = u16(data+6);
        if (ns < openedNs || ns <= lastNs || ns > now || now - ns >= kForceAgeNs ||
            v > pressureMax(modelFor(type))) return false;
        lastNs = ns;
        if (!v) pending = {ns, 0, 0};
        else { pending.sampleNs = ns; pending.value = v; }
        return true;
    }
    ForceBatch take() {
        ForceBatch value = pending;
        pending = {};
        return value;
    }
};

// Allow one delayed retry per revision after an actual transport error.
// Do not keep a failed accessory awake indefinitely. No retry is armed on
// a profile mismatch, a stale revision or a failed property publication.
struct ScanPlan {
    uint64_t revision = 0, retryAt = 0;
    unsigned attempts = 0;
    bool due(uint64_t ticket, uint64_t now) const {
        return revision != ticket || (retryAt && now >= retryAt);
    }
    bool begin(uint64_t ticket, uint64_t now) {
        if (!due(ticket,now)) return false;
        attempts = ticket == revision ? attempts + 1 : 1;
        retryAt = 0;
        revision = ticket;
        return true;
    }
    void result(int rc, uint64_t now) {
        if ((rc == NVT_ERR_TIMEOUT || rc == NVT_ERR_BUS) && attempts == 1 && now <= UINT64_MAX-250)
            retryAt = now+250;
    }
    uint32_t waitMs(uint64_t now, uint32_t limit) const {
        if (!retryAt || !limit) return limit;
        if (retryAt <= now) return 1;
        return retryAt-now < limit ? uint32_t(retryAt-now) : limit;
    }
};

// A queued tap can outlive its logical finger: DOWN and UP may both
// still be in the pacer. Cancel from wire state on entry only, so the
// second report of a paced cancellation is not repeatedly discarded.
inline bool cancelFingersOnPen(MuyuPenPalmGate &gate, bool routed, bool pending, uint64_t nowMs) {
    const bool entering = !gate.state.active;
    muyu_pen_palm_gate_pen(&gate, 1u, nowMs);
    if (!routed) return entering && pending;
    return muyu_pen_palm_gate_step(&gate, 0, 1, nowMs, MUYU_PEN_PALM_TAIL_MS) == MUYU_PEN_PALM_CANCEL;
}

// Called only after a complete ordinary or reassembled hand matrix.
// During debounce the touch core may have a slot but no HID contact yet.
inline MuyuPenPalmAction fingerGate(MuyuPenPalmGate &gate, const nvt_touch_core &core,
                                    unsigned count, bool routed, uint64_t nowMs) {
    if (!count && (gate.wait_for_lift ||
                   muyu_pen_should_suppress_finger(&gate.state, nowMs, MUYU_PEN_PALM_TAIL_MS))) {
        for (const auto &slot : core.slots) {
            if (slot.active) { count = 1; break; }
        }
    }
    const bool clear = !count && !routed && core.have_reference && !core.noise_spike_frames &&
                       core.last_max_delta < NVT_NOISE_THRESHOLD;
    return muyu_pen_palm_gate_observe(&gate, count, routed, clear, nowMs, MUYU_PEN_PALM_TAIL_MS);
}

// A valid four-way scan may have three transfers without a complete hand
// matrix. Two lost groups or 100 ms of broken input must not pin a contact.
struct HandWatch {
    uint64_t started = 0;
    unsigned skipped = 0;
    void clear() { skipped = 0; started = 0; }
    uint32_t waitMs(uint64_t nowMs, uint32_t budget) const {
        if (!skipped || !budget) return budget;
        if (nowMs < started || nowMs - started >= kPenGoneMs) return 1;
        const unsigned left = kPenGoneMs - unsigned(nowMs - started);
        return left < budget ? left : budget;
    }
    bool check(uint64_t nowMs, bool active, bool newGap) {
        if (!active) { clear(); return false; }
        if (newGap) {
            if (!skipped) started = nowMs;
            ++skipped;
        }
        if (skipped && (skipped >= 8 || nowMs < started || nowMs-started >= kPenGoneMs)) {
            clear();
            return true;
        }
        return false;
    }
};

// A failed enable or model selection never permits a session. Leave the old model
// before activating a different one, and roll back a partial activation.
struct Scanner {
    unsigned applied = 0;
    bool uncertain = false;
    void reset(bool knownOff) { applied = 0; uncertain = !knownOff; }

    template<class Enable, class Select>
    int configure(unsigned target, Enable enable, Select select) {
        if (target > 2u) return NVT_ERR_PARAM;
        if (!uncertain && applied == target) return 0;
        if (uncertain || applied) {
            int rc = enable(false);
            reset(!rc);
            if (rc) return rc;
        }
        if (!target) return 0;
        int rc = enable(true);
        if (!rc) rc = select(target);
        if (rc) {
            reset(!enable(false));
            return rc;
        }
        applied = target;
        return 0;
    }
};

struct Motion {
    PenPairing pair{};
    RingHistory ring{};
    FingerQuarters hand{};
    uint8_t handMode = 0;
    bool handReady = false;
    uint64_t session = 0, lastNs = 0;
    uint16_t lastCounter = 0;
    MuyuPenModel model = MUYU_PEN_MODEL_M80P;
    bool qualified = false, pending = false;
    uint64_t valid = 0, checksumErrors = 0, rejected = 0, empty = 0, stale = 0, withRing = 0;

    void stop() {
        pair.reset();
        ring = {};
        hand.reset();
        handReady = false;
        session = lastNs = 0;
        qualified = pending = false;
    }
    bool start(uint64_t token, unsigned type) {
        if (session || (type != 1 && type != 2) || !token) return false;
        model = modelFor(type);
        if (!pair.begin(token, token, model, kForceAgeNs)) return false;
        session = token;
        return true;
    }

    template<class Move, class Leave>
    void tick(uint64_t token, ForceBatch batch, uint64_t now, Move move, Leave leave) {
        if (!session || token != session) return;
        // Preserve a queued zero before expiring its old stroke. A quick
        // re-press in that same batch must still start a separate stroke.
        if (batch.releaseNs && pair.refreshesStroke(batch.releaseNs, now)) {
            if (pair.pressure(token, token, batch.releaseNs, now, 0, move)) ring = {};
            batch.releaseNs = 0;
        }
        if (!batch.releaseNs && batch.sampleNs && pair.refreshesStroke(batch.sampleNs, now)) {
            pair.pressure(token, token, batch.sampleNs, now, batch.value, move);
            batch.sampleNs = 0;
        }
        pair.expire(now, [&] { qualified = pending = false; ring = {}; leave(); });
        if (batch.releaseNs) {
            if (pair.pressure(token, token, batch.releaseNs, now, 0, move)) ring = {};
        }
        if (batch.sampleNs) pair.pressure(token, token, batch.sampleNs, now, batch.value, move);
        if (lastNs && (now < lastNs || now - lastNs >= kPanelAgeNs)) {
            lastNs = 0;
            qualified = pending = false;
        }
    }

    template<class Move, class Leave>
    Result frame(uint64_t token, Firmware fw, const uint8_t *wire, size_t len,
                 const uint8_t *peek, uint64_t ns, uint64_t now, unsigned rotation,
                 Move move, Leave leave, int16_t *fingerMatrix = nullptr, size_t nodes = 0) {
        handReady = false;
        if (!session || token != session || !ns || ns > now || now - ns >= kPanelAgeNs) {
            hand.reset();
            ++stale;
            return Result::changed;
        }
        Packet p{};
        const auto status = decode(fw, wire, len, p, peek, peek ? kHeader : 0);
        if (status != Result::pen) {
            hand.reset();
            if (status == Result::badChecksum) ++checksumErrors;
            else if (status != Result::other) ++rejected;
            pending = false;
            return status;
        }
        const auto delta = uint16_t(p.counter - lastCounter);
        if (lastNs && (ns <= lastNs || !delta || delta >= 0x8000u)) {
            hand.reset();
            ++stale;
            return Result::changed;
        }
        if (lastNs && ns - lastNs >= kPanelAgeNs) {
            pair.leave(lastNs, leave);
            ring = {};
            pending = qualified = false;
        }
        if (pending && ns - lastNs >= kEntryNs) pending = false;
        // Only a full, new, checksum-verified four-part matrix is eligible
        // for the existing touch/palm pipeline. Never publish a partial one.
        if (p.mode != handMode || ns - lastNs >= kEntryNs) hand.reset();
        handMode = p.mode;
        if (nvt_frame_type_valid(p.mode) && fingerMatrix)
            handReady = hand.append(p,fingerMatrix,nodes);
        else hand.reset();
        ++valid;
        lastCounter = p.counter;
        lastNs = ns;
        const auto e = estimate(p, model);
        if (!e.inRange()) {
            ++empty;
            ring = {};
            pair.leave(ns, leave);
            qualified = pending = false;
            return status;
        }
        if (e.hasRing()) ++withRing;
        // The first scan can be a short tap. Only admit it with independent
        // recent pressure, a contact flag and four strong localized traces.
        // Hover and incomplete evidence still need a second panel sample.
        const bool confirmed = !p.hover && e.hasRing() && e.x.strength >= 1500 &&
                               e.y.strength >= 1500 && pair.freshEntryForce(ns,now,kEntryNs);
        if (!qualified && !pending && !confirmed) {
            pending = true;
            return status;
        }
        pending = false;
        qualified = true;
        const auto calibrated = pose(e, model, p.hover, &ring);
        PenSample position{};
        position.point = {calibrated.y, calibrated.x};
        position.axes.tiltX = calibrated.tiltY;
        position.axes.tiltY = calibrated.tiltX;
        // Same panel convention as finger reporting. WindowServer owns
        // display rotation, so only the static panel flip is applied here.
        if (rotation == 2 || rotation == 3) {
            position.point.x = kXMax - position.point.x;
            position.axes.tiltX = -position.axes.tiltX;
        }
        if (rotation == 0 || rotation == 2) {
            position.point.y = kYMax - position.point.y;
            position.axes.tiltY = -position.axes.tiltY;
        }
        if (!pair.position(token, ns, now, p.counter, true, true, !p.hover, position,
                           move, leave)) ++stale;
        return status;
    }
};

} // namespace muyutouch::stylus::o81
