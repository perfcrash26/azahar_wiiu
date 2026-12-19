// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The 5 s JIT report lines: why regions stop, and the time split of hand-backs and VFP calls

#include <algorithm>
#include <string>
#include <fmt/format.h>
#include "core/arm/dyncom/jit_ppc/arm_jit.h"

namespace ArmJitPPC {

std::string StopReport() {
    std::string out;
    for (int n = 0; n < 8; n++) {
        u32 best = 1; // key 0: regions that end in a branch
        for (u32 k = 2; k < 1024; k++)
            if (g_stats.stops[k] > g_stats.stops[best])
                best = k;
        if (!g_stats.stops[best])
            break;
        out += fmt::format(" {:08x}x{}", g_stats.stop_example[best], g_stats.stops[best]);
        g_stats.stops[best] = 0;
    }
    std::fill(std::begin(g_stats.stops), std::end(g_stats.stops), 0u);
    return out.empty() ? out : "; stops:" + out;
}

std::string TimeReport() {
    static const char* names[OneClassCount] = {"vfp-data", "vfp-move", "vfp-ldst", "cp15",
                                               "excl",     "mul",      "dspmul",   "sat",
                                               "mrs",      "regshift", "dual",     "media",
                                               "clrex",    "other", "vfp-cdp"};
    auto& s = g_stats;
    const double arm = static_cast<double>(std::max<u64>(s.arm_ticks, 1));
    u64 calls = 0, ticks = 0;
    for (u32 i = 0; i < OneClassCount; i++) {
        calls += s.one_calls[i];
        ticks += s.one_ticks[i];
    }
    std::string out = fmt::format(
        "JITTIME arm={} ticks: regions {:.1f}% (native {:.1f}%, handed back {:.1f}%), outside regions "
        "{:.1f}%; entries {} ({:.0f} ticks/entry); handed back {} ({:.0f} ticks each):",
        s.arm_ticks, 100.0 * s.region_ticks / arm, 100.0 * (s.region_ticks - std::min(ticks, s.region_ticks)) / arm,
        100.0 * ticks / arm, 100.0 * (s.arm_ticks - std::min(s.region_ticks, s.arm_ticks)) / arm, s.runs,
        s.runs ? double(s.region_ticks) / s.runs : 0.0, calls, calls ? double(ticks) / calls : 0.0);
    for (u32 n = 0; n < 6; n++) {
        u32 best = 0;
        for (u32 i = 1; i < OneClassCount; i++)
            if (s.one_ticks[i] > s.one_ticks[best])
                best = i;
        if (!s.one_calls[best])
            break;
        out += fmt::format(" {}={}x{:.0f}({:.1f}%)", names[best], s.one_calls[best],
                           double(s.one_ticks[best]) / s.one_calls[best], 100.0 * s.one_ticks[best] / arm);
        s.one_ticks[best] = 0;
        s.one_calls[best] = 0;
    }
    std::fill(std::begin(s.one_calls), std::end(s.one_calls), 0u);
    std::fill(std::begin(s.one_ticks), std::end(s.one_ticks), 0u);
    // vfp-cdp by operation: .s/.d, then the VFPv2 name (opc = bits 23,21,20; bit 6)
    static const char* base[8][2] = {{"vmla", "vmls"}, {"vnmls", "vnmla"}, {"vmul", "vnmul"},
                                     {"vadd", "vsub"}, {"vdiv", "?"},       {"?", "?"},
                                     {"?", "?"},       {"ext", "ext"}};
    out += fmt::format("; vfp-cdp ops: fast-op fallbacks zero={} denormal={} inf/nan={} vector={} result={};",
                       s.cdp_why[0], s.cdp_why[1], s.cdp_why[2], s.cdp_why[3], s.cdp_why[4]);
    std::fill(std::begin(s.cdp_why), std::end(s.cdp_why), 0u);
    out += fmt::format(" vmla-family factor-zero={} acc-zero={} normal={} other={};", s.cdp_mla[0],
                       s.cdp_mla[1], s.cdp_mla[2], s.cdp_mla[3]);
    std::fill(std::begin(s.cdp_mla), std::end(s.cdp_mla), 0u);
    for (u32 n = 0; n < 8; n++) {
        u32 best = 0;
        for (u32 i = 1; i < 1024; i++)
            if (s.cdp_ticks[i] > s.cdp_ticks[best])
                best = i;
        if (!s.cdp_calls[best])
            break;
        const u32 opc = (best >> 6) & 7;
        out += fmt::format(" {}{}.{}={}x{:.0f}({:.1f}%)", base[opc][(best >> 5) & 1],
                           opc == 7 ? fmt::format("{:x}/{}", (best >> 1) & 0xf, best & 1) : "",
                           (best >> 9) ? "d" : "s", s.cdp_calls[best],
                           double(s.cdp_ticks[best]) / s.cdp_calls[best],
                           100.0 * s.cdp_ticks[best] / arm);
        s.cdp_ticks[best] = 0;
        s.cdp_calls[best] = 0;
    }
    std::fill(std::begin(s.cdp_calls), std::end(s.cdp_calls), 0u);
    std::fill(std::begin(s.cdp_ticks), std::end(s.cdp_ticks), 0u);
    s.arm_ticks = s.region_ticks = 0;
    return out;
}

} // namespace ArmJitPPC
