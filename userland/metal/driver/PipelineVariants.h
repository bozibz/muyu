// SPDX-License-Identifier: BSD-2-Clause-Patent
// The variants of a pipeline for what it has met: a set of coded textures, or a threadgroup's size. PIPELINE is a pointer;
// tests/metal/pipeline_variants.cpp has its own.
#pragma once
#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <stdint.h>
#include <thread>
#include <vector>

template <typename Pipeline> class PipelineVariants {
public:
    // MAKE returns a pipeline for WANTED, null when the compiler refuses it, or nothing when there is no memory for one now. A refusal
    // is final, and compiling again for each draw is slow; memory comes back, and the code is still in Metal's cache then.
    // Concurrent threads requesting the same WANTED wait on the first in-flight compile instead of duplicate XPC compiles, while
    // same-thread re-entrant calls proceed without self-deadlocking and converge on the first stored result.
    template <typename Make> std::optional<Pipeline> find(uint64_t wanted, Make make) {
        const std::thread::id me = std::this_thread::get_id();
        bool owned = false;
        {
            std::unique_lock lock(_lock);
            for (;;) {
                if (const auto known = std::ranges::find(_variants, wanted, &Variant::wanted); known != _variants.end())
                    return known->pipeline;
                const auto busy = std::ranges::find(_inFlight, wanted, &InFlight::wanted);
                if (busy == _inFlight.end()) {
                    _inFlight.push_back({wanted, me});
                    owned = true;
                    break;
                }
                if (busy->owner == me) break;
                _ready.wait(lock);
            }
        }
        struct InFlightGuard {
            PipelineVariants *self;
            uint64_t key;
            bool active;
            ~InFlightGuard() {
                if (!active) return;
                std::lock_guard lock(self->_lock);
                std::erase_if(self->_inFlight, [&](const InFlight &f) { return f.wanted == key; });
                self->_ready.notify_all();
            }
        } guard{this, wanted, owned};

        const std::optional<Pipeline> made = make();
        if (made) {
            std::lock_guard lock(_lock);
            if (const auto known = std::ranges::find(_variants, wanted, &Variant::wanted); known != _variants.end())
                return known->pipeline;
            _variants.push_back({wanted, *made});
        }
        return made;
    }

    size_t size() {
        std::lock_guard lock(_lock);
        return _variants.size();
    }

private:
    struct Variant {
        uint64_t wanted;
        Pipeline pipeline;
    };
    struct InFlight {
        uint64_t wanted;
        std::thread::id owner;
    };
    std::mutex _lock;
    std::condition_variable _ready;
    std::vector<Variant> _variants;
    std::vector<InFlight> _inFlight;
};
