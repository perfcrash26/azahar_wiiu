// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// The kernel's HLE lock is taken on every SVC (thousands per frame). On the Wii U std::mutex goes
// through OSFastMutex, which works with the scheduler and interrupts off; this lock is one native
// compare-and-swap when uncontended. Elsewhere it is std::recursive_mutex.

#ifdef __WIIU__
#include <atomic>
#include <cstdint>
#include <coreinit/thread.h>

namespace Common {

class FastRecursiveMutex {
public:
    void lock() {
        const std::uintptr_t me = Self();
        if (owner.load(std::memory_order_relaxed) == me) {
            depth++;
            return;
        }
        std::uintptr_t expected = 0;
        while (!owner.compare_exchange_weak(expected, me, std::memory_order_acquire,
                                            std::memory_order_relaxed)) {
            expected = 0;
            OSYieldThread();
        }
        depth = 1;
    }
    bool try_lock() {
        const std::uintptr_t me = Self();
        if (owner.load(std::memory_order_relaxed) == me) {
            depth++;
            return true;
        }
        std::uintptr_t expected = 0;
        if (!owner.compare_exchange_strong(expected, me, std::memory_order_acquire,
                                           std::memory_order_relaxed))
            return false;
        depth = 1;
        return true;
    }
    void unlock() {
        if (--depth == 0)
            owner.store(0, std::memory_order_release);
    }

private:
    static std::uintptr_t Self() {
        return reinterpret_cast<std::uintptr_t>(OSGetCurrentThread());
    }
    std::atomic<std::uintptr_t> owner{0};
    unsigned depth = 0; // touched only by the owner
};

} // namespace Common
#else
#include <mutex>
namespace Common {
using FastRecursiveMutex = std::recursive_mutex;
}
#endif
