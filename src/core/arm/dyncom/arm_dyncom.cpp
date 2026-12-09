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
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/wiiu_fastmem.h"
#include "common/wiiu_perf.h"
#include "core/arm/dyncom/arm_dyncom_interpreter.h"
#include "core/arm/dyncom/arm_dyncom_trans.h"
#include "core/arm/skyeye_common/armstate.h"
#include "core/core.h"
#include "core/core_timing.h"
#if defined(__WIIU__)
#endif

namespace Core {

// Translation-cache statistics (logged every 5 s): what clears the cache and how much is retranslated
DynComStats dyncom_stats;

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
    if (break_flag) [[unlikely]] {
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
    const u32 ticks_executed = InterpreterMainLoop(state.get());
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
