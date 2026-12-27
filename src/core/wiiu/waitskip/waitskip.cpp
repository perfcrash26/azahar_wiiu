// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <array>
#include <chrono>
#include <vector>
#include "common/logging/log.h"
#include "core/arm/arm_interface.h"
#include "core/arm/dyncom/guest_hooks.h"
#include "core/arm/skyeye_common/armstate.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/process.h"
#include "core/memory.h"
#include "core/wiiu/waitskip/waitskip.h"
#include "core/wiiu/waitskip/waitskip_rule.h"

namespace AzaharWiiU::WaitSkip {

namespace {

struct Loop {
    const Signature* sig = nullptr;
    u32 head = 0;
    LoopState state;
    // this 2 s window (WAITSKIP line)
    u64 hits = 0, skips = 0, skipped = 0;
    u64 window_tick = 0;
    bool window_open = false;
};

constexpr u32 MaxLoops = 4;
std::array<Loop, MaxLoops> g_loops;
u32 g_count = 0;
std::chrono::steady_clock::time_point g_next_log;

void Log(u64 now) {
    for (u32 i = 0; i < g_count; i++) {
        Loop& l = g_loops[i];
        if (!l.window_open)
            continue;
        const u64 elapsed = now > l.window_tick ? now - l.window_tick : 0;
        LOG_INFO(Core, "WAITSKIP {} {:08X} hits={} skips={} skipped={} ticks ({:.1f}% of {}) iter={}", l.sig->name,
                 l.head, l.hits, l.skips, l.skipped,
                 elapsed ? 100.0 * static_cast<double>(l.skipped) / static_cast<double>(elapsed) : 0.0, elapsed,
                 l.state.prev);
        l.hits = l.skips = l.skipped = 0;
        l.window_tick = now;
    }
}

AzaharGuestHooks::Result Hook(ARMul_State& cpu, void* user) {
    Loop& l = *static_cast<Loop*>(user);
    const u64 now = cpu.system.GetRunningCore().GetTimer().GetTicks() + AzaharGuestHooks::g_slice_instrs;
    if (!l.window_open) {
        l.window_open = true;
        l.window_tick = now;
    }
    l.hits++;
    AzaharGuestHooks::Result r;
    if (Arrive(l.state, cpu.Reg[13], cpu.Reg[4], now, l.sig->max_iter)) {
        l.skips++;
        l.skipped += cpu.NumInstrsToExecute - AzaharGuestHooks::g_slice_instrs;
        r.end_slice = true;
    }
    if ((l.hits & 63) == 1) { // the host clock now and then (2 s windows)
        const auto t = std::chrono::steady_clock::now();
        if (t >= g_next_log) {
            Log(now);
            g_next_log = t + std::chrono::seconds(2);
        }
    }
    return r;
}

} // namespace

int Start(Core::System& system) {
    const auto process = system.Kernel().GetCurrentProcess();
    if (!process || !process->codeset) {
        LOG_INFO(Core, "WAITSKIP none (no process)");
        return 0;
    }
    const auto& seg = process->codeset->CodeSegment();
    std::vector<u8> text(seg.size);
    system.Memory().ReadBlock(*process, seg.addr, text.data(), text.size());
    const auto plan = Plan(true, text.data(), text.size(), static_cast<u32>(seg.addr));
    g_count = 0;
    for (const Match& m : plan) {
        if (g_count >= MaxLoops) {
            LOG_INFO(Core, "WAITSKIP {} {:08X} not hooked (more than {} loops)", m.sig->name, m.head, MaxLoops);
            continue;
        }
        Loop& l = g_loops[g_count];
        l = Loop{};
        l.sig = m.sig;
        l.head = m.head;
        if (!AzaharGuestHooks::Install(m.head, Hook, &l)) {
            LOG_INFO(Core, "WAITSKIP {} {:08X} not hooked (hook table full)", m.sig->name, m.head);
            continue;
        }
        g_count++;
        LOG_INFO(Core, "WAITSKIP found {} at {:08X}, head {:08X}", m.sig->name, m.start, m.head);
    }
    if (plan.empty())
        LOG_INFO(Core, "WAITSKIP none (no known loop in {:X} bytes of text)", text.size());
    g_next_log = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    return static_cast<int>(g_count);
}

} // namespace AzaharWiiU::WaitSkip
