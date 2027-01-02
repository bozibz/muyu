// SPDX-License-Identifier: BSD-2-Clause-Patent
// Keep transport credit separate from encoder storage. No allocations or
// waits on the message receive path. Call these helpers with the owner lock.
#pragma once
#include <stdint.h>

namespace pianovideo::admission {

constexpr unsigned kWindow = 8;
constexpr uint64_t kReplyLimitMs = 3000;

struct Ticket {
    uint64_t request = 0;
    uint64_t since = 0;
    bool waiting = false;
};

struct Queue {
    int free = -1, next = -1;
    unsigned accepted = 0, deferred = 0;
    bool immediate() const { return !deferred && accepted < kWindow; }
    bool ready() const { return next >= 0 && accepted < kWindow; }
};

template<class Job, unsigned N>
inline Queue inspect(const Job (&jobs)[N]) {
    static_assert(N > kWindow);
    Queue q{};
    for (unsigned i = 0; i < N; ++i) {
        const auto &j=jobs[i];
        if (!j.active) {
            if (q.free < 0) q.free=int(i);
        } else if (!j.reply.waiting) {
            ++q.accepted;
        } else {
            ++q.deferred;
            if (q.next < 0 || j.serial < jobs[q.next].serial) q.next=int(i);
        }
    }
    return q;
}

inline bool expired(const Ticket &r, uint64_t now) {
    return r.waiting && now >= r.since && now-r.since >= kReplyLimitMs;
}

// FinishDelayedFrames may return before an asynchronous callback. Only
// release the finish request when the final decoded picture is deliverable
// and its guest transaction is reserved. The picture retains its own credit
// and invalidate debt until the real Demt reply.
struct FinalPicture {
    unsigned pending, owed;
    bool accepted, synchronous, hasImage, otherWork, failed;
    bool canAnswerFinish() const {
        return pending == 1u && owed == 1u && accepted && !synchronous &&
               hasImage && !otherWork && !failed;
    }
    uint64_t takeFinish(bool &wanted, uint64_t &deadline, uint64_t request, uint64_t now) const {
        if (!canAnswerFinish() || !wanted || !request || now >= deadline) return 0;
        wanted = false;
        deadline = 0;
        return request;
    }
};

// A drained transport and a completed client callback are distinct events.
// Only a final asynchronous image whose finish has already been answered
// can be idle. Preserve its request, slot and invalidate debt. The original
// queue deadline still applies until the consumer actually drains the queue.
struct CallbackWait {
    static constexpr uint64_t kIdleLimitMs = 30000; // bound retained resources of an abandoned client
    uint64_t request = 0, probeAt = 0, idleUntil = 0, budget = 0;

    void begin(uint64_t id, uint64_t sent, uint64_t queueDeadline) {
        *this = {};
        if (!id || queueDeadline <= sent) return;
        request = id;
        budget = queueDeadline - sent;
        probeAt = sent + 50u;
    }
    bool pending(uint64_t id) const { return request && id == request; }
    bool parked(uint64_t id) const { return pending(id) && idleUntil != 0; }
    bool due(uint64_t id, uint64_t now) const {
        return pending(id) && !idleUntil && now >= probeAt;
    }
    bool observe(uint64_t id, uint64_t now, uint64_t deadline, bool drained) {
        if (!due(id, now) || now >= deadline) return false;
        probeAt = now + 100u;
        if (!drained) return false;
        idleUntil = now + kIdleLimitMs;
        return true;
    }
    // New work may depend on the outstanding callback. Restore a single
    // bounded progress interval, even if more frames arrive behind it.
    void demand(uint64_t id, uint64_t now, uint64_t &deadline) {
        if (!pending(id)) return;
        if (idleUntil && now < idleUntil) {
            deadline = idleUntil - now > budget ? now + budget : idleUntil;
        }
        *this = {};
    }
    template <class Guest>
    bool expired(const Guest &g, uint64_t now) const {
        if (parked(g.request)) return !g.replied && now >= idleUntil;
        return g.expired(now);
    }
};

// A buffer return and its picture ACK can arrive in either order. Never
// overwrite a live slot. The worker handles the ACK before reusing it.
inline bool deferReuse(bool prefetch, bool picturePending, bool hasSurface, uint32_t id,
                       int current, unsigned slots, uint32_t deliveredId) {
    return prefetch && picturePending && hasSurface && id && current >= 0 &&
           unsigned(current)<slots && deliveredId == id;
}
} // namespace pianovideo::admission
