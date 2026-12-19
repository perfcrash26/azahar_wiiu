// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// threadtime=1 (see diag/thread_time.h)

#include <algorithm>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/diag/thread_time.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/thread.h"
#include "video_core/wiiu_meas.h"

namespace ArmJitPPC {

namespace {
// Bet C items 23/24 (threadtime=1): time slices and sync SVCs per guest thread
struct GuestThreadTime {
    u64 us = 0, slices = 0, svc = 0, waits = 0, arbitrate = 0, signals = 0;
    u32 prio = 0, entry = 0, core = 0;
};
std::unordered_map<u32, GuestThreadTime> g_guest_threads;
// Bet C item 25: per guest core, emulated time, and the part of it while the other core (0 <-> 1)
// also had a thread running or ready (work a second host core could have run in parallel)
u64 g_core_us[2] = {}, g_core_overlap_us[2] = {};
u32 g_guest_current = ~0u;
} // namespace

namespace {
void GuestThreadSvc(u32 svc) {
    auto it = g_guest_threads.find(g_guest_current);
    if (it == g_guest_threads.end())
        return;
    auto& t = it->second;
    t.svc++;
    if (svc == 0x24 || svc == 0x25 || svc == 0x0A) // WaitSynchronization1 / N, SleepThread
        t.waits++;
    else if (svc == 0x22) // ArbitrateAddress
        t.arbitrate++;
    else if (svc == 0x18 || svc == 0x14 || svc == 0x16) // SignalEvent, ReleaseMutex, ReleaseSemaphore
        t.signals++;
}

} // namespace

void LogGuestThreads() {
    if (g_guest_threads.empty())
        return;
    std::vector<std::pair<u64, u32>> order;
    u64 all = 0;
    for (const auto& [tid, t] : g_guest_threads) {
        order.emplace_back(t.us, tid);
        all += t.us;
    }
    std::sort(order.rbegin(), order.rend());
    std::string line;
    for (std::size_t i = 0; i < order.size() && i < 8; i++) {
        const auto& t = g_guest_threads[order[i].second];
        line += fmt::format(" {}:{}({},{:x}):{}/{:.0f},{},{} {} {} {}", t.core, order[i].second,
                            t.prio, t.entry, t.us / 1000, all ? 100.0 * t.us / all : 0.0, t.slices, t.svc,
                            t.waits, t.arbitrate, t.signals);
    }
    LOG_INFO(Core_ARM11, "GUESTTHREADS c:t(p,entry):ms/%,slices,svc w a s:{}", line);
    LOG_INFO(Core_ARM11,
             "GUESTOVERLAP guest core 0: {} ms, of it {} ms while core 1 had work; core 1: {} ms, of it {} ms "
             "while core 0 had work",
             g_core_us[0] / 1000, g_core_overlap_us[0] / 1000, g_core_us[1] / 1000, g_core_overlap_us[1] / 1000);
    g_core_us[0] = g_core_us[1] = g_core_overlap_us[0] = g_core_overlap_us[1] = 0;
    g_guest_threads.clear();
}

ThreadSlice ThreadTimeBegin(Kernel::KernelSystem& kernel, u32 core) {
    ThreadSlice slice;
    if (core < 2) {
        auto& other = kernel.GetThreadManager(1 - core);
        const Kernel::Thread* ot = other.GetCurrentThread();
        slice.other_busy = (ot && ot->status == Kernel::ThreadStatus::Running) || other.HaveReadyThreads();
    }
    g_thread_svc_hook = &GuestThreadSvc;
    const Kernel::Thread* th = kernel.GetThreadManager(core).GetCurrentThread();
    slice.tid = th ? th->GetThreadId() : ~0u;
    auto& g = g_guest_threads[slice.tid];
    if (th)
        g.prio = th->current_priority, g.entry = th->entry_point, g.core = core;
    g_guest_current = slice.tid;
    WiiUMeas::g_guest_thread = slice.tid & 0xFF;
    return slice;
}

void ThreadTimeEnd(const ThreadSlice& slice, u32 core, u64 us) {
    auto& g = g_guest_threads[slice.tid];
    g.us += us;
    g.slices++;
    if (core < 2) {
        g_core_us[core] += us;
        if (slice.other_busy)
            g_core_overlap_us[core] += us;
    }
}

} // namespace ArmJitPPC
