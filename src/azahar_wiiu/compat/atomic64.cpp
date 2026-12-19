// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstdint>
#include <cstring>
#include <coreinit/spinlock.h>

// devkitPPC has no libatomic, and the Espresso can't do 64-bit atomics natively, so GCC's
// out-of-line 8-byte atomic calls are implemented here with one global lock.
// asm labels avoid clashing with GCC's builtin declarations of these names.

namespace {
OSSpinLock lock{};

// Call counts by caller (return address), read and reset by wiiu_atomic64_top() for the PERF
// report: shows who pays for the global lock. Updated under the lock.
struct Caller {
    std::uintptr_t pc;
    std::uint32_t n;
};
constexpr int NumCallers = 512;
Caller callers[NumCallers];
std::uint32_t total_calls = 0;

struct Guard {
    explicit Guard(void* ra) {
        OSUninterruptibleSpinLock_Acquire(&lock);
        total_calls++;
        const auto pc = reinterpret_cast<std::uintptr_t>(ra);
        std::uint32_t h = static_cast<std::uint32_t>(pc >> 2) * 2654435761u;
        for (int i = 0; i < 8; i++) {
            Caller& c = callers[(h + i) % NumCallers];
            if (c.pc == pc || c.pc == 0) {
                c.pc = pc;
                c.n++;
                break;
            }
        }
    }
    ~Guard() {
        OSUninterruptibleSpinLock_Release(&lock);
    }
};
} // namespace

extern "C" {

// Top callers since the last call (sorted, at most max), total calls; resets the counts
int wiiu_atomic64_top(std::uintptr_t* pcs, std::uint32_t* counts, int max, std::uint32_t* total) {
    static Caller snap[NumCallers];
    OSUninterruptibleSpinLock_Acquire(&lock);
    std::memcpy(snap, callers, sizeof(callers));
    std::memset(callers, 0, sizeof(callers));
    *total = total_calls;
    total_calls = 0;
    OSUninterruptibleSpinLock_Release(&lock);
    int n = 0;
    for (int k = 0; k < max; k++) {
        int best = -1;
        for (int i = 0; i < NumCallers; i++)
            if (snap[i].n && (best < 0 || snap[i].n > snap[best].n))
                best = i;
        if (best < 0)
            break;
        pcs[n] = snap[best].pc;
        counts[n] = snap[best].n;
        snap[best].n = 0;
        n++;
    }
    return n;
}

uint64_t AtomicLoad8(const volatile void* mem, int) __asm__("__atomic_load_8");
uint64_t AtomicLoad8(const volatile void* mem, int) {
    Guard guard(__builtin_return_address(0));
    return *static_cast<const volatile uint64_t*>(mem);
}

void AtomicStore8(volatile void* mem, uint64_t value, int) __asm__("__atomic_store_8");
void AtomicStore8(volatile void* mem, uint64_t value, int) {
    Guard guard(__builtin_return_address(0));
    *static_cast<volatile uint64_t*>(mem) = value;
}

uint64_t AtomicExchange8(volatile void* mem, uint64_t value, int) __asm__("__atomic_exchange_8");
uint64_t AtomicExchange8(volatile void* mem, uint64_t value, int) {
    Guard guard(__builtin_return_address(0));
    auto* p = static_cast<volatile uint64_t*>(mem);
    const uint64_t old = *p;
    *p = value;
    return old;
}

bool AtomicCompareExchange8(volatile void* mem, void* expected, uint64_t desired, bool, int,
                            int) __asm__("__atomic_compare_exchange_8");
bool AtomicCompareExchange8(volatile void* mem, void* expected, uint64_t desired, bool, int, int) {
    Guard guard(__builtin_return_address(0));
    auto* p = static_cast<volatile uint64_t*>(mem);
    uint64_t want;
    std::memcpy(&want, expected, sizeof(want));
    const uint64_t current = *p;
    if (current == want) {
        *p = desired;
        return true;
    }
    std::memcpy(expected, &current, sizeof(current));
    return false;
}

#define FETCH_OP(name, op)                                                                         \
    uint64_t AtomicFetch##name##8(volatile void* mem, uint64_t value, int) __asm__(                \
        "__atomic_fetch_" #name "_8");                                                             \
    uint64_t AtomicFetch##name##8(volatile void* mem, uint64_t value, int) {                       \
        Guard guard(__builtin_return_address(0));                                                                               \
        auto* p = static_cast<volatile uint64_t*>(mem);                                            \
        const uint64_t old = *p;                                                                   \
        *p = old op value;                                                                         \
        return old;                                                                                \
    }

FETCH_OP(add, +)
FETCH_OP(sub, -)
FETCH_OP(and, &)
FETCH_OP(or, |)
FETCH_OP(xor, ^)

// Watchdog (core-0 stall diagnosis): the lock word (owner thread, 0 = free) and recursion
std::uint32_t wiiu_atomic64_owner() {
    return *reinterpret_cast<volatile std::uint32_t*>(&lock);
}

} // extern "C"
