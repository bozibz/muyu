// SPDX-License-Identifier: MIT
// Dense indexed geometry can be limited by the second vertex pass when
// binning. Pixel bandwidth alone cannot distinguish it from full-screen quads.
// Shared by Turnip's Darwin backend and the offline policy tests.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>

namespace tu_a735 {

enum class Mode : uint8_t { Bandwidth, Auto, Sysmem, Gmem, Trace };
inline Mode parse(const char *v) {
    if (!v || !std::strcmp(v, "auto")) return Mode::Auto;
    if (!std::strcmp(v, "trace")) return Mode::Trace;
    if (!std::strcmp(v, "sysmem")) return Mode::Sysmem;
    if (!std::strcmp(v, "gmem")) return Mode::Gmem;
    return Mode::Bandwidth;  // "off" or malformed override
}

// Zero-initialised with tu_render_pass_state. These are counts, never reads of
// GPU index data. A secondary CB contributes only its own completed draws.
struct Work {
    uint32_t draws, indices, programs, indexTypes;

    static uint32_t saturated(uint32_t previous, uint64_t extra) {
        return extra >= UINT32_MAX - previous ? UINT32_MAX : previous + uint32_t(extra);
    }
    void record(uint32_t count, uint32_t instances, uint32_t indexType, uint32_t shader) {
        if (count < 3 || !instances || indexType >= 32) return;
        draws = saturated(draws, 1u);
        indices = saturated(indices, uint64_t(count) * instances);
        programs += shader;
        indexTypes |= 1u << indexType;
    }
    void merge(const Work &other) {
        draws = saturated(draws, other.draws);
        indices = saturated(indices, other.indices);
        programs += other.programs;
        indexTypes |= other.indexTypes;
    }
    bool dense(uint32_t allDraws, uint64_t pixels, uint32_t tiles) const {
        // Multi-tile, at least one submitted triangle per 12 pixels. Exclude
        // mixed direct/indirect work and overflows instead of guessing.
        return draws && draws == allDraws && draws != UINT32_MAX && indices != UINT32_MAX &&
               indices >= 32768u && pixels && 4ull * indices >= pixels && tiles >= 2u && tiles <= 48u;
    }
};

struct Pass {
    uint64_t chip;
    uint32_t layers, views, subpasses, colors;
    bool clear, depth, load, msaa, transient, fetch, query, transformFeedback, special;

    bool eligible() const {
        return chip == 0x43030b00u && layers == 1u && views <= 1u && subpasses == 1u && colors == 1u &&
               clear && depth && !load && !msaa && !transient && !fetch && !query && !transformFeedback && !special;
    }
};

// Use both lengths reported by Turnip. A direct render has no binning
// timestamps. Reject empty, reversed, partial or implausible measurements.
inline uint32_t elapsed(uint64_t start, uint64_t end, uint64_t binStart, uint64_t binEnd) {
    if (!start || end <= start || (!!binStart != !!binEnd) || (binStart && binEnd <= binStart)) return 0;
    const uint64_t render = end - start, bin = binEnd - binStart;
    if (render > UINT32_MAX || bin > UINT32_MAX) return 0;
    // Both reads use CP_ALWAYS_ON_COUNTER. With concurrent binning the BV
    // and BR intervals can overlap. Charge that shared interval just once.
    const uint64_t lo = start > binStart ? start : binStart;
    const uint64_t hi = end < binEnd ? end : binEnd;
    const uint64_t total = render + bin - (hi > lo ? hi - lo : 0u);
    return total <= UINT32_MAX ? uint32_t(total) : 0u;
}

// The submit mutex serializes completed measurements. Recording threads only
// touch the two atomics. No waits, GPU readbacks, or extra submissions.
struct History {
    enum class Choice : uint8_t { Learn, Baseline, Direct, Tiled };
    struct Decision {
        bool sample, sysmem, baseline;
    };

    Decision next() {
        const Choice c = choice.load(std::memory_order_acquire);
        const uint32_t ticket = issued.fetch_add(1u, std::memory_order_relaxed);
        // Alternate ABBA to avoid sampling all cold frames on one path.
        // Cap the initial burst even if a queue records far ahead of completion.
        // Revisit one pair per 128 passes to follow frequency / scene changes.
        if (c == Choice::Learn && ticket < 32u)
            return {true, (ticket & 3u) == 1u || (ticket & 3u) == 2u, false};
        if ((ticket & 127u) < 2u && ticket >= 128u)
            return {true, bool(ticket & 1u), false};
        return {false, c == Choice::Direct, c == Choice::Learn || c == Choice::Baseline};
    }

    // Called once for each completed probe, never from the draw recording path.
    Choice complete(bool sysmem, uint32_t ticks) {
        if (!ticks) {
            if (invalid < 4u && ++invalid == 4u) choice.store(Choice::Baseline, std::memory_order_release);
            return choice.load(std::memory_order_relaxed);
        }
        invalid = 0;
        auto &samples = sysmem ? direct : tiled;
        samples.add(ticks);
        if (!direct.ready() || !tiled.ready()) return choice.load(std::memory_order_relaxed);
        const uint64_t a = direct.median(), b = tiled.median();
        // A small separation is not enough evidence to replace the bandwidth model.
        const Choice winner = a * 10 <= b * 9 ? Choice::Direct :
                              b * 10 <= a * 9 ? Choice::Tiled : Choice::Baseline;
        choice.store(winner, std::memory_order_release);
        return winner;
    }

    Choice current() const { return choice.load(std::memory_order_acquire); }

 private:
    struct Recent {
        uint32_t ticks[5]{}, pos = 0, used = 0;
        bool ready() const { return used == 5u; }
        void add(uint32_t t) {
            ticks[pos] = t;
            pos = (pos + 1u) % 5u;
            if (used < 5u) ++used;
        }
        uint32_t median() const {
            uint32_t copy[5];
            std::memcpy(copy, ticks, sizeof(copy));
            for (unsigned i = 1; i < 5; ++i) {
                const uint32_t t = copy[i];
                unsigned j = i;
                while (j && copy[j - 1] > t) { copy[j] = copy[j - 1]; --j; }
                copy[j] = t;
            }
            return copy[2];
        }
    } direct, tiled;
    unsigned invalid = 0;
    std::atomic<Choice> choice{Choice::Learn};
    std::atomic<uint32_t> issued{0};
};

} // namespace tu_a735
