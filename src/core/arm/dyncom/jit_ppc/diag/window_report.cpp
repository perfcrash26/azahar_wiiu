// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The JIT's lines of the 5 s stats window (dyncom's MaybeLogStats calls these): FASTMEM, JIT,
// LEDGER, the time split, FUSAMP (sampler) and JITLDST

#include <algorithm>
#include <iterator>
#include <string>
#include <utility>
#include <vector>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/fastmem/fastmem.h"
#include "core/arm/dyncom/jit_ppc/fastmem/sites.h"

namespace ArmJitPPC {

bool g_ldst_count = false;
u32 g_ldst_runs[LdStKinds] = {};

namespace {
// C1 ledger: time base 62.15625 MHz
constexpr double TicksPerMs = 62156.25;
void LogLedgerSlowPaths(Stats& j) {
    static const char* const kinds[6] = {"unmapped", "memory", "gpu-cached", "watchpoint",
                                         "misaligned", "other"};
    std::string line;
    for (int k = 0; k < 6; k++)
        if (j.slow_kind_calls[k])
            line += fmt::format(" {}={}x/{:.0f}ms", kinds[k], j.slow_kind_calls[k],
                                j.slow_kind_ticks[k] / TicksPerMs);
    std::vector<std::pair<u32, u32>> pages;
    for (const auto& [page, n] : g_slow_pages)
        pages.emplace_back(n, page);
    std::sort(pages.rbegin(), pages.rend());
    std::string top;
    for (std::size_t i = 0; i < pages.size() && i < 8; i++)
        top += fmt::format(" {:05x}000:{}", pages[i].second, pages[i].first);
    LOG_INFO(Core_ARM11, "LEDGER slow paths by page type:{}; top pages:{}", line, top);
    static const char* const regions[5] = {"dsp-ram", "vram", "heap-nullptr", "other", "heap-mapped"};
    std::string rl;
    for (int r = 0; r < 5; r++)
        for (int w = 0; w < 2; w++)
            if (j.slow_region_calls[r][w])
                rl += fmt::format(" {}-{}={}x/{:.0f}ms", regions[r], w ? "write" : "read",
                                  j.slow_region_calls[r][w], j.slow_region_ticks[r][w] / TicksPerMs);
    LOG_INFO(Core_ARM11, "LEDGER slow paths by region:{}", rl);
    for (int r = 0; r < 5; r++)
        for (int w = 0; w < 2; w++)
            j.slow_region_calls[r][w] = j.slow_region_ticks[r][w] = 0;
    g_slow_pages.clear();
    for (int k = 0; k < 6; k++)
        j.slow_kind_calls[k] = j.slow_kind_ticks[k] = 0;
}

void LogLedger(Stats& j, u64 svc_ms) {
    // C1 ledger (time base 62.15625 MHz): the ARM run time split into region code,
    // dyncom hand-backs (incl. the VFP fallback), memory slow paths, fastmem faults,
    // outside regions; compile and SVC time beside it
    u64 back = 0;
    for (u64 t : j.one_ticks)
        back += t;
    const u32 faults_now = g_fm_faults;
    static u32 faults_last = 0;
    const double fault_ms = double(faults_now - faults_last) * g_fm_fault_ticks / TicksPerMs;
    faults_last = faults_now;
    LOG_INFO(Core_ARM11,
             "LEDGER core1 ms in this window: ARM run {:.0f} = region code {:.0f} (of it: hand-backs {:.0f}, "
             "slow memory {:.0f} in {} calls, fastmem faults ~{:.0f}) + outside regions {:.0f}; "
             "compile {:.0f} in {}; SVC {} ",
             j.arm_ticks / TicksPerMs, j.region_ticks / TicksPerMs, back / TicksPerMs,
             j.slow_ticks / TicksPerMs, j.slow_calls, fault_ms,
             (j.arm_ticks - std::min(j.region_ticks, j.arm_ticks)) / TicksPerMs,
             j.compile_ticks / TicksPerMs, j.compile_calls, svc_ms);
    LogLedgerSlowPaths(j);
    j.slow_calls = j.slow_ticks = j.compile_calls = j.compile_ticks = 0;
}

void LogTimeAndSamples(Stats& j) {
    {
        const std::string time = TimeReport();
        const auto ops = time.find("; vfp-cdp ops:");
        LOG_INFO(Core_ARM11, "{}", time.substr(0, ops));
        if (ops != std::string::npos)
            LOG_INFO(Core_ARM11, "JITCDP{}", time.substr(ops + 9));
    }
    if (g_ldst_count) {
        const u32* c = g_ldst_runs;
        LOG_INFO(Core_ARM11,
                 "JITLDST single loads/stores run (load/store): base sp {}/{} pc {}/{} other first {}/{} "
                 "other reused {}/{}",
                 c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7]);
        std::fill(std::begin(g_ldst_runs), std::end(g_ldst_runs), 0u);
    }
}
} // namespace

void ReportFastmemWindow() {
    if (Fastmem::g_base) {
        u32 mapped = 0, maps = 0, unmaps = 0;
        Fastmem::Stats(mapped, maps, unmaps);
        LOG_INFO(Core_ARM11, "FASTMEM blocks mapped {} ({} MB), maps {} unmaps {}; sites {}, faults {} (unknown {}); "
                 "checked-path PCs {}, sites patched {}",
                 mapped, mapped / 8, maps, unmaps, g_site_count, g_fm_faults,
                 g_fm_unknown, NoFastCount(), g_fm_flushes);
    }
}

void ReportWindow(u64 svc_ms) {
    if (!g_enabled)
        return;
    auto& j = g_stats;
    LOG_INFO(Core_ARM11,
             "JIT regions compiled={} (thumb {}) failed={} write-leaks={} via-dyncom={} links={} code={} KB flushes={} (skipped {}) evicted={}; "
             "ran {} entries; instrs JIT {} dyncom ARM {} Thumb {} ({:.1f}% JIT); ticks {}{}",
             j.compiled, j.thumb_compiled, j.failed, j.write_leaks, j.via_dyncom, j.links, j.code_bytes / 1024, j.flushes, j.flush_skips, j.evicted,
             j.runs, j.instrs, j.interp[0], j.interp[1],
             100.0 * j.instrs / std::max<u64>(j.instrs + j.interp[0] + j.interp[1], 1), j.total,
             StopReport());
    if (g_jit_dup)
        LOG_INFO(Core_ARM11, "{}", Jit::DupReport());
    if (g_dispstat)
        LOG_INFO(Core_ARM11, "{}", DispReport());
    LogLedger(j, svc_ms);
    LogTimeAndSamples(j);
    LogOneProf();
    LogCdpMode();
    j.runs = j.instrs = j.total = j.interp[0] = j.interp[1] = 0;
}

} // namespace ArmJitPPC
