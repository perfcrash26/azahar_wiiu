// Copyright 2014-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <chrono>
#include "common/logging/log.h"
#include <cstdlib>
#include <cstring>
#include <memory>
#include "core/arm/dyncom/arm_dyncom.h"
#include "core/arm/dyncom/guest_prof.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/wiiu_fastmem.h"
#include "common/wiiu_perf.h"
#include "core/arm/dyncom/arm_dyncom_interpreter.h"
#include "core/arm/dyncom/arm_dyncom_trans.h"
#include "core/arm/skyeye_common/armstate.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/thread.h"
#include "video_core/wiiu_meas.h"
#include <unordered_map>
#if defined(__WIIU__)
#endif

namespace Core {

// Translation-cache statistics (logged every 5 s): what clears the cache and how much is retranslated
DynComStats dyncom_stats;

static u64 s_svc_ms_last = 0;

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

static void LogGuestThreads() {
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

static void MaybeLogStats() {
    static u32 calls = 0;
    if ((++calls & 1023) != 0)
        return;
    using Clock = std::chrono::steady_clock;
    static auto last = Clock::now();
    const auto now = Clock::now();
    if (now - last < std::chrono::seconds(5))
        return;
    last = now;
    if (::ArmJitPPC::g_thread_time)
        LogGuestThreads();
    auto& s = dyncom_stats;
    LOG_INFO(Core_ARM11,
             "DYNCOM pagetable switches={} same={}; clears invalidate={} full={} other={} "
             "buffer-full={}; translated blocks={} insts={}; cache entries={}",
             s.clear_pagetable, s.pagetable_same, s.clear_invalidate, s.clear_full, s.clear_other,
             s.buffer_full, s.blocks, s.insts, s.entries);
    LOG_INFO(Core_ARM11, "ARM exec {} ms, SVCs {} ms, ARM alone {} ms in the last window",
             s.exec_us / 1000, s.svc_us / 1000, (s.exec_us - std::min(s.svc_us, s.exec_us)) / 1000);
    {
        // The SVCs that took the most time (0x32 SendSyncRequest = HLE services incl. GSP/GPU)
        std::string top;
        for (int n = 0; n < 6; n++) {
            int best = 0;
            for (int i = 1; i < 128; i++)
                if (s.svc_num_us[i] > s.svc_num_us[best])
                    best = i;
            if (!s.svc_num_us[best])
                break;
            top += fmt::format(" {:02x}:{}ms/{}", best, s.svc_num_us[best] / 1000, s.svc_num_calls[best]);
            s.svc_num_us[best] = 0;
        }
        LOG_INFO(Core_ARM11, "SVCTIME{}", top);
    }
    if (Fastmem::g_base) {
        u32 mapped = 0, maps = 0, unmaps = 0;
        Fastmem::Stats(mapped, maps, unmaps);
        LOG_INFO(Core_ARM11, "FASTMEM blocks mapped {} ({} MB), maps {} unmaps {}; sites {}, faults {} (unknown {}); "
                 "checked-path PCs {}, sites patched {}",
                 mapped, mapped / 8, maps, unmaps, ArmJitPPC::g_site_count, ArmJitPPC::g_fm_faults,
                 ArmJitPPC::g_fm_unknown, ArmJitPPC::NoFastCount(), ArmJitPPC::g_fm_flushes);
    }
    s_svc_ms_last = s.svc_us / 1000;
    s = {};
    if (ArmJitPPC::g_enabled) {
        auto& j = ArmJitPPC::g_stats;
        LOG_INFO(Core_ARM11,
                 "JIT regions compiled={} failed={} write-leaks={} via-dyncom={} links={} code={} KB flushes={} (skipped {}) evicted={}; "
                 "ran {} entries; instrs JIT {} dyncom ARM {} Thumb {} ({:.1f}% JIT); ticks {}{}",
                 j.compiled, j.failed, j.write_leaks, j.via_dyncom, j.links, j.code_bytes / 1024, j.flushes, j.flush_skips, j.evicted,
                 j.runs, j.instrs, j.interp[0], j.interp[1],
                 100.0 * j.instrs / std::max<u64>(j.instrs + j.interp[0] + j.interp[1], 1), j.total,
                 ArmJitPPC::StopReport());
        if (ArmJitPPC::g_jit_dup)
            LOG_INFO(Core_ARM11, "{}", ArmJitPPC::Jit::DupReport());
        if (ArmJitPPC::g_dispstat)
            LOG_INFO(Core_ARM11, "{}", ArmJitPPC::DispReport());
        {
            // C1 ledger (time base 62.15625 MHz): the ARM run time split into region code,
            // dyncom hand-backs (incl. the VFP fallback), memory slow paths, fastmem faults,
            // outside regions; compile and SVC time beside it
            constexpr double TicksPerMs = 62156.25;
            u64 back = 0;
            for (u64 t : j.one_ticks)
                back += t;
            const u32 faults_now = ArmJitPPC::g_fm_faults;
            static u32 faults_last = 0;
            const double fault_ms = double(faults_now - faults_last) * ArmJitPPC::g_fm_fault_ticks / TicksPerMs;
            faults_last = faults_now;
            LOG_INFO(Core_ARM11,
                     "LEDGER core1 ms in this window: ARM run {:.0f} = region code {:.0f} (of it: hand-backs {:.0f}, "
                     "slow memory {:.0f} in {} calls, fastmem faults ~{:.0f}) + outside regions {:.0f}; "
                     "compile {:.0f} in {}; SVC {} ",
                     j.arm_ticks / TicksPerMs, j.region_ticks / TicksPerMs, back / TicksPerMs,
                     j.slow_ticks / TicksPerMs, j.slow_calls, fault_ms,
                     (j.arm_ticks - std::min(j.region_ticks, j.arm_ticks)) / TicksPerMs,
                     j.compile_ticks / TicksPerMs, j.compile_calls, s_svc_ms_last);
            {
                static const char* const kinds[6] = {"unmapped", "memory", "gpu-cached", "watchpoint",
                                                     "misaligned", "other"};
                std::string line;
                for (int k = 0; k < 6; k++)
                    if (j.slow_kind_calls[k])
                        line += fmt::format(" {}={}x/{:.0f}ms", kinds[k], j.slow_kind_calls[k],
                                            j.slow_kind_ticks[k] / TicksPerMs);
                std::vector<std::pair<u32, u32>> pages;
                for (const auto& [page, n] : ArmJitPPC::g_slow_pages)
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
                if (!ArmJitPPC::g_slow_callers.empty()) {
                    std::vector<std::pair<u32, u32>> callers;
                    for (const auto& [pc, n] : ArmJitPPC::g_slow_callers)
                        callers.emplace_back(n, pc);
                    std::sort(callers.rbegin(), callers.rend());
                    std::string cl;
                    for (std::size_t i = 0; i < callers.size() && i < 12; i++)
                        cl += fmt::format(" {:08x}:{}", callers[i].second, callers[i].first);
                    LOG_INFO(Core_ARM11, "LEDGER heap slow calls by guest pc:{}", cl);
                    ArmJitPPC::g_slow_callers.clear();
                }
                for (int r = 0; r < 5; r++)
                    for (int w = 0; w < 2; w++)
                        j.slow_region_calls[r][w] = j.slow_region_ticks[r][w] = 0;
                ArmJitPPC::g_slow_pages.clear();
                for (int k = 0; k < 6; k++)
                    j.slow_kind_calls[k] = j.slow_kind_ticks[k] = 0;
            }
            j.slow_calls = j.slow_ticks = j.compile_calls = j.compile_ticks = 0;
        }
        if (ArmJitPPC::g_count)
            ArmJitPPC::CountReportWindow(); // (the exit report is lost when the exit hangs)
        {
            const std::string time = ArmJitPPC::TimeReport();
            const auto ops = time.find("; vfp-cdp ops:");
            LOG_INFO(Core_ARM11, "{}", time.substr(0, ops));
            if (ops != std::string::npos)
                LOG_INFO(Core_ARM11, "JITCDP{}", time.substr(ops + 9));
        }
#if defined(__WIIU__)
        if (ArmJitPPC::g_tier2)
        {
            // t2opt bit 0x100: the old line (bisect of the Cemu tier-2 stall)
            if (ArmJitPPC::g_tier2_opt & 0x100) {
                LOG_INFO(Core_ARM11, "TIER2 regions {} of {} compiled, {} instrs", j.tier2, j.compiled,
                         j.tier2_instrs);
            } else {
                // words per ARM instruction x10, integer math
                const u64 w1 = j.tier1_code * 10 / 4 / std::max<u64>(j.tier1_instrs, 1);
                const u64 w2 = j.tier2_code * 10 / 4 / std::max<u64>(j.tier2_instrs, 1);
                LOG_INFO(Core_ARM11, "TIER2 regions {} of {} compiled, {} instrs; PPC words per ARM instr x10: tier1 {} tier2 {}",
                         j.tier2, j.compiled, j.tier2_instrs, w1, w2);
            }
            LOG_INFO(Core_ARM11, "{}", ArmJitPPC::Tier2Report());
        }
#endif
        if (ArmJitPPC::g_ldst_count) {
            const u32* c = ArmJitPPC::g_ldst_runs;
            LOG_INFO(Core_ARM11,
                     "JITLDST single loads/stores run (load/store): base sp {}/{} pc {}/{} other first {}/{} "
                     "other reused {}/{}",
                     c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7]);
            std::fill(std::begin(ArmJitPPC::g_ldst_runs), std::end(ArmJitPPC::g_ldst_runs), 0u);
        }
        j.runs = j.instrs = j.total = j.interp[0] = j.interp[1] = 0;
    }
}

ARM_DynCom::ARM_DynCom(Core::System& system_, Memory::MemorySystem& memory,
                       PrivilegeMode initial_mode, u32 id,
                       std::shared_ptr<Core::Timing::Timer> timer)
    : ARM_Interface(id, timer), system(system_) {
    state = std::make_unique<ARMul_State>(system, memory, initial_mode);
    // The JIT is created on the first ExecuteInstructions, on the emulation thread: its code
    // area may only be written (switched writable) from the codegen core, and with the gx2core2
    // split this constructor runs on core 2 (system load), which hung the console (p31)
    if (id == 0)
        WiiUPerf::SetGuestPc(&state->Reg[15]); // phase-4 sampler reads the guest PC
}

ARM_DynCom::~ARM_DynCom() = default;

void ARM_DynCom::Run() {
    // (H1 harness: after its replays the guest must not run on; the frontend ends the run)
    if (break_flag || ArmJitPPC::g_bench_done) [[unlikely]] {
        return;
    }
    ExecuteInstructions(std::max<s64>(timer->GetDowncount(), 0));
    dyncom_stats.entries = state->instruction_cache.size();
    MaybeLogStats();
}

void ARM_DynCom::Step() {
    if (break_flag) [[unlikely]] {
        return;
    }
    ExecuteInstructions(1);
}

void ARM_DynCom::ClearInstructionCache() {
    if (dyncom_stats.clear_reason == 0)
        dyncom_stats.clear_other++;
    dyncom_stats.clear_reason = 0;
    state->instruction_cache.clear();
    state->InvalidateBlockLookup();
    if (jit)
        jit->Flush();
    saved_caches.clear();
    ResetTranslationBuffer();
    state->cache_generation = trans_cache_generation;
    saved_generation = trans_cache_generation;
}

void ARM_DynCom::InvalidateCacheRange(u32, std::size_t) {
    dyncom_stats.clear_invalidate++;
    dyncom_stats.clear_reason = 1;
    ClearInstructionCache();
}

void ARM_DynCom::SetPageTable(const std::shared_ptr<Memory::PageTable>& page_table) {
#ifndef __WIIU__
    // Reference A/B: CITRA_DYNCOM_OLDCLEAR=1 clears on every switch (the pre-P1 behaviour)
    static const bool old_clear = std::getenv("CITRA_DYNCOM_OLDCLEAR") != nullptr;
    if (old_clear) {
        ClearInstructionCache();
        current_page_table = page_table;
        return;
    }
#endif
    if (page_table == current_page_table) {
        dyncom_stats.pagetable_same++;
        return;
    }
    dyncom_stats.clear_pagetable++;
    if (jit)
        jit->Flush();
    // Saved caches from before a buffer reset point at overwritten blocks
    if (saved_generation != trans_cache_generation) {
        saved_caches.clear();
        saved_generation = trans_cache_generation;
    }
    if (state->cache_generation != trans_cache_generation) {
        state->instruction_cache.clear();
        state->cache_generation = trans_cache_generation;
    }
    if (current_page_table)
        saved_caches[current_page_table] = std::move(state->instruction_cache);
    state->instruction_cache.clear();
    if (auto it = saved_caches.find(page_table); it != saved_caches.end()) {
        state->instruction_cache = std::move(it->second);
        saved_caches.erase(it);
    }
    state->InvalidateBlockLookup();
    current_page_table = page_table;
}

std::shared_ptr<Memory::PageTable> ARM_DynCom::GetPageTable() const {
    return nullptr;
}

void ARM_DynCom::SetPC(u32 pc) {
    state->Reg[15] = pc;
}

u32 ARM_DynCom::GetPC() const {
    return state->Reg[15];
}

u32 ARM_DynCom::GetReg(int index) const {
    return state->Reg[index];
}

void ARM_DynCom::SetReg(int index, u32 value) {
    state->Reg[index] = value;
}

u32 ARM_DynCom::GetVFPReg(int index) const {
    return state->ExtReg[index];
}

void ARM_DynCom::SetVFPReg(int index, u32 value) {
    state->ExtReg[index] = value;
}

u32 ARM_DynCom::GetVFPSystemReg(VFPSystemRegister reg) const {
    return state->VFP[reg];
}

void ARM_DynCom::SetVFPSystemReg(VFPSystemRegister reg, u32 value) {
    state->VFP[reg] = value;
}

u32 ARM_DynCom::GetCPSR() const {
    return state->Cpsr;
}

void ARM_DynCom::SetCPSR(u32 cpsr) {
    state->Cpsr = cpsr;
}

u32 ARM_DynCom::GetCP15Register(CP15Register reg) const {
    return state->CP15[reg];
}

void ARM_DynCom::SetCP15Register(CP15Register reg, u32 value) {
    state->CP15[reg] = value;
}

void ARM_DynCom::ExecuteInstructions(u64 num_instructions) {
    if (ArmJitPPC::g_enabled && !jit) [[unlikely]] {
        jit = std::make_unique<ArmJitPPC::Jit>(*state);
        state->jit = jit.get();
    }
    if (jit)
        jit->RunPendingFlush();
    state->NumInstrsToExecute = num_instructions;
    // (SVCs add their ticks inside the loop, so the JIT's total comes from the timer)
    const u64 ticks_before = jit && timer ? timer->GetTicks() : 0;
    const auto t0 = std::chrono::steady_clock::now();
    const u32 tb0 = ArmJitPPC::Tick();
    if (GuestProf::g_on) [[unlikely]] {
        const Kernel::Thread* th = system.Kernel().GetThreadManager(GetID()).GetCurrentThread();
        GuestProf::Slice(th ? th->GetThreadId() : 0xFF);
    }
    u32 guest_tid = ~0u;
    bool other_busy = false;
    if (::ArmJitPPC::g_thread_time && GetID() < 2) [[unlikely]] {
        auto& other = system.Kernel().GetThreadManager(1 - GetID());
        const Kernel::Thread* ot = other.GetCurrentThread();
        other_busy = (ot && ot->status == Kernel::ThreadStatus::Running) || other.HaveReadyThreads();
    }
    if (::ArmJitPPC::g_thread_time) [[unlikely]] {
        ::ArmJitPPC::g_thread_svc_hook = &GuestThreadSvc;
        const Kernel::Thread* th = system.Kernel().GetThreadManager(GetID()).GetCurrentThread();
        guest_tid = th ? th->GetThreadId() : ~0u;
        auto& g = g_guest_threads[guest_tid];
        if (th)
            g.prio = th->current_priority, g.entry = th->entry_point, g.core = GetID();
        g_guest_current = guest_tid;
        WiiUPerf::SetGuestThread(guest_tid);
        WiiUMeas::g_guest_thread = guest_tid & 0xFF;
    }
    const u32 ticks_executed = InterpreterMainLoop(state.get());
    if (::ArmJitPPC::g_thread_time) [[unlikely]] {
        auto& g = g_guest_threads[guest_tid];
        const u64 us = static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                            std::chrono::steady_clock::now() - t0)
                                            .count());
        g.us += us;
        g.slices++;
        if (GetID() < 2) {
            g_core_us[GetID()] += us;
            if (other_busy)
                g_core_overlap_us[GetID()] += us;
        }
    }
    if (jit)
        ArmJitPPC::g_stats.arm_ticks += ArmJitPPC::Tick() - tb0;
    dyncom_stats.exec_us +=
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    if (timer) {
        timer->AddTicks(ticks_executed);
    }
    if (jit && timer)
        ArmJitPPC::g_stats.total += timer->GetTicks() - ticks_before;
    state->ServeBreak();
}

void ARM_DynCom::SaveContext(ThreadContext& ctx) {
    ctx.cpu_registers = state->Reg;
    ctx.cpsr = state->Cpsr;
    ctx.fpu_registers = state->ExtReg;
    ctx.fpscr = state->VFP[VFP_FPSCR];
    ctx.fpexc = state->VFP[VFP_FPEXC];
}

void ARM_DynCom::LoadContext(const ThreadContext& ctx) {
    state->Reg = ctx.cpu_registers;
    state->Cpsr = ctx.cpsr;
    state->ExtReg = ctx.fpu_registers;
    state->VFP[VFP_FPSCR] = ctx.fpscr;
    state->VFP[VFP_FPEXC] = ctx.fpexc;
}

void ARM_DynCom::PrepareReschedule() {
    state->NumInstrsToExecute = 0;
}

} // namespace Core
