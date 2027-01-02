// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded per-level command buffer pool that resets command buffers on recycle so Mesa Turnip's
// tu_cs_reset retains CS BOs across frames instead of creating and closing kernel BOs per pass.
#pragma once
#include <array>
#include <cstddef>
#include <mutex>
#include <vector>

namespace adreno {

template <typename Handle, size_t PrimaryCap = 16, size_t SecondaryCap = 64>
class CommandBufferPool {
public:
    static constexpr size_t primaryCap = PrimaryCap;
    static constexpr size_t secondaryCap = SecondaryCap;

    // Pop a recycled handle for LEVEL (0 = primary, 1 = secondary), or call ALLOC() if empty.
    template <typename Alloc>
    Handle acquire(unsigned level, Alloc &&alloc) {
        {
            std::lock_guard lock(_mutex);
            if (level < 2 && !_free[level].empty()) {
                Handle handle = _free[level].back();
                _free[level].pop_back();
                return handle;
            }
        }
        return alloc();
    }

    // Reset and return HANDLE to the pool for LEVEL. If reset fails or the pool is at cap, call FREE(handle).
    template <typename Reset, typename Free>
    bool recycle(unsigned level, Handle handle, Reset &&reset, Free &&destroy) {
        if (!handle) return false;
        const bool canReset = level < 2 && reset(handle);
        if (canReset) {
            std::lock_guard lock(_mutex);
            if (_free[level].size() < capOf(level)) {
                _free[level].push_back(handle);
                return true;
            }
        }
        destroy(handle);
        return false;
    }

    // Destroy every pooled handle (for device teardown).
    template <typename Free>
    void drain(Free &&destroy) {
        std::array<std::vector<Handle>, 2> doomed;
        {
            std::lock_guard lock(_mutex);
            doomed[0].swap(_free[0]);
            doomed[1].swap(_free[1]);
        }
        for (unsigned level = 0; level < 2; ++level)
            for (Handle handle : doomed[level])
                destroy(handle);
    }

    size_t size(unsigned level) const {
        if (level >= 2) return 0;
        std::lock_guard lock(_mutex);
        return _free[level].size();
    }

    static constexpr size_t capOf(unsigned level) { return level == 0 ? PrimaryCap : SecondaryCap; }

private:
    mutable std::mutex _mutex;
    std::array<std::vector<Handle>, 2> _free;
};

}  // namespace adreno
