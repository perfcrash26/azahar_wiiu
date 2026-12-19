// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// dispstat=1: C++ dispatch round trips (DISPSTAT lines)

#include <algorithm>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <fmt/format.h>
#include "core/arm/dyncom/jit_ppc/arm_jit.h"

namespace ArmJitPPC {

// dispstat (pa31): every pass through the C++ dispatch loop with the JIT on. reason: 0 a region runs (a
// round trip: generated code came back to C++ and goes in again), 1 budget too short for the region, 2 cold
// (not hot yet), 3 not compilable, 4 slot holds another PC, 5 Thumb. Times: from a region's return to the
// next region's entry, split by whether dyncom ran instructions in between.
bool g_dispstat = false;
namespace {
constexpr u32 kDispReasons = 6;
u64 g_disp_n[kDispReasons];
u64 g_gap_ticks[2], g_gap_n[2]; // [0] nothing in between (pure round trip), [1] dyncom ran
u64 g_ret_instrs = 0;
u32 g_ret_tick = 0;
bool g_after_region = false;
std::unordered_map<u32, u32> g_disp_pcs[2]; // [0] round-trip entries, [1] dyncom entries (cold/uncompilable/other)
} // namespace

void DispStat(u32 pc, u32 reason, bool) {
    g_disp_n[std::min(reason, kDispReasons - 1)]++;
    auto& m = g_disp_pcs[reason == 0 ? 0 : 1];
    if (reason != 1 && (m.size() < 8192 || m.count(pc)))
        m[pc]++;
}
void DispRegionReturn(u64 num_instrs) {
    g_ret_tick = Tick();
    g_ret_instrs = num_instrs;
    g_after_region = true;
}
void DispRegionEnter(u64 num_instrs) {
    if (!g_after_region)
        return;
    const u32 k = num_instrs != g_ret_instrs ? 1 : 0;
    g_gap_ticks[k] += Tick() - g_ret_tick;
    g_gap_n[k]++;
    g_after_region = false;
}
std::string DispReport() {
    static const char* const names[kDispReasons] = {"round-trip", "budget", "cold", "uncompilable", "other-pc", "thumb"};
    std::string s = "DISPSTAT per window:";
    for (u32 r = 0; r < kDispReasons; r++)
        s += fmt::format(" {}={}", names[r], g_disp_n[r]);
    constexpr double TicksPerUs = 62.15625;
    for (u32 k = 0; k < 2; k++)
        s += fmt::format("; {} {} x {:.2f} us", k ? "region->dyncom->region" : "region->region via C++", g_gap_n[k],
                         g_gap_n[k] ? g_gap_ticks[k] / TicksPerUs / g_gap_n[k] : 0.0);
    for (u32 k = 0; k < 2; k++) {
        std::vector<std::pair<u32, u32>> v;
        for (const auto& [pc, n] : g_disp_pcs[k])
            v.emplace_back(n, pc);
        std::sort(v.rbegin(), v.rend());
        s += k ? "; top dyncom entries:" : "; top round-trip PCs:";
        for (std::size_t i = 0; i < v.size() && i < 12; i++)
            s += fmt::format(" {:08x}:{}", v[i].second, v[i].first);
        g_disp_pcs[k].clear();
    }
    std::fill(std::begin(g_disp_n), std::end(g_disp_n), 0);
    g_gap_ticks[0] = g_gap_ticks[1] = g_gap_n[0] = g_gap_n[1] = 0;
    return s;
}

} // namespace ArmJitPPC
