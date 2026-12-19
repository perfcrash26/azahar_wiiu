// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <mutex>
#include <utility>
#include <vector>
#include "common/common_types.h"

namespace VideoCore::ListPool {

/// predpool=1: the command-list copies the IRQ predictor makes on the emulation thread are
/// recycled once the GPU thread has run them (no malloc/free per list and frame)
inline bool g_on = false;

namespace detail {
inline std::mutex mutex;
inline std::vector<std::vector<u32>> pool;
} // namespace detail

/// GPU thread: a list copy it no longer needs
inline void Give(std::vector<u32>&& v) {
    if (!g_on || v.capacity() < 64)
        return;
    std::scoped_lock lock{detail::mutex};
    if (detail::pool.size() < 128) {
        v.clear();
        detail::pool.push_back(std::move(v));
    }
}

/// Emulation thread: an empty vector with room for at least `words` if one is pooled
inline std::vector<u32> Take(u32 words) {
    if (g_on) {
        std::scoped_lock lock{detail::mutex};
        auto& p = detail::pool;
        for (std::size_t i = p.size(); i-- > 0;) {
            if (p[i].capacity() >= words) {
                std::vector<u32> v = std::move(p[i]);
                p[i] = std::move(p.back());
                p.pop_back();
                return v;
            }
        }
    }
    return {};
}

} // namespace VideoCore::ListPool
