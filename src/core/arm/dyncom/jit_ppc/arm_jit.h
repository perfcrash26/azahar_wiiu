// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// P4: ARM -> PowerPC region JIT in front of the dyncom interpreter.
// At dyncom's DISPATCH, a hot ARM-mode PC is compiled into a region: the longest run of
// supported instructions from it. A region always executes exactly n instructions, so dyncom
// runs it only when its remaining budget covers n, which keeps ticks and stop points identical.

#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>
#include "common/common_types.h"

struct ARMul_State;

// 32-bit PowerPC host (devkitPPC defines only __PPC__; Linux GCC also __powerpc__)
#if (defined(__powerpc__) || defined(__PPC__)) && !defined(__powerpc64__) && !defined(__PPC64__)
#define CITRA_JIT_PPC32 1
#endif

namespace ArmJitPPC {

/// Set by the frontend before the CPU cores are created (battery key jit=1, or a "jit" file).
extern bool g_enabled;

/// Console bisect switches (battery key jitdiag=N): 1 compile but never run generated code,
/// 2 no region linking, 4 no inline dispatcher, 8 trace compiles/runs to g_trace.
enum : u32 { DiagNoExec = 1, DiagNoLink = 2, DiagNoDispatch = 4, DiagTrace = 8 };
extern u32 g_diag;
/// Native VFP loads/stores (VLDR/VSTR/VLDM/VSTM/VPUSH/VPOP) instead of dyncom (battery key jitvldst=1)
extern bool g_vfp_ldst;
/// VFP data processing through JitVfpCdp (dyncom's cpdo routines, no interpreter loop): jitvcdp=1
extern bool g_vfp_cdp;
/// VMOV core <-> single and VMRS from FPSCR natively (jitvmov=1)
extern bool g_vfp_move;
/// Single-precision VADD/VSUB/VMUL natively on the plain-FPSCR, normal-number path (jitvfast=1)
extern bool g_vfp_fast;
/// Tier-2 regions (tier2=1): dynarmic's A32 front end + our PowerPC backend (tier2.inc) where it
/// supports every op of a block; tier 1 builds the rest
extern bool g_tier2;
/// Tier-2 code-quality steps (battery key t2opt, bisect): 1 fused flags, 2 direct operands and
/// immediates, 4 ADDC/SUBFC carry path, 8 guest-register aliasing, 0x10 cold memory paths, 0x20 VFP single-register moves, 0x40 FP add/sub/mul/neg/abs, 0x80 VCMP and FPSCR NZCV, 0x200 64-bit values (LDRD/STRD, VLDR/VSTR/VMOV.64), 0x400 FP div/sqrt, 0x800 cached conditional blocks, 0x1000 flush-free joins after them; default all but 0x100
extern u32 g_tier2_opt;
/// fptest=1: at JIT start, native PPC single-precision ops vs dyncom's VFP routines on random
/// normal operands (bit-exactness for the native fast paths); results over the log
extern bool g_fptest;
/// Raw line sink for DiagTrace (the frontend's UDP sender; must not lock or allocate).
extern void (*g_trace)(const char* line, int len);
/// DiagTrace around the first runs of generated code (dyncom calls it; after: ran >= 0).
void TraceRun(u32 pc, const void* code, int ran);

/// Runs a region (and the regions it links to) within budget; returns the instructions run.
using RegionFn = u32 (*)(ARMul_State* cpu, u32 budget);

struct Stats {
    u64 compiled = 0, failed = 0, code_bytes = 0, runs = 0, instrs = 0, flushes = 0, total = 0, via_dyncom = 0, links = 0;
    u64 interp[2] = {}; // dyncom-run instructions: ARM, Thumb
    u64 evicted = 0;     // compiled regions dropped by a slot-table collision (recompiled later)
    u64 tier2 = 0, tier2_instrs = 0; // regions (and their instructions) built by the tier-2 backend
    u64 tier2_code = 0, tier1_code = 0, tier1_instrs = 0; // bytes and instructions per tier (code quality)
    u64 write_leaks = 0; // JIT code about to run with the code area still writable (a bug; repaired)
    // Time base ticks (PPC hosts): in InterpreterMainLoop, in region code (JitRunOne included),
    // and per class of instruction handed back to dyncom (JitRunOne calls and their ticks)
    u64 arm_ticks = 0, region_ticks = 0;
    u64 one_calls[16] = {}, one_ticks[16] = {};
    // Why regions stop: by instruction bits 20-27 plus bits 4 and 7 (an example word each)
    u32 stops[1024] = {};
    u32 stop_example[1024] = {};
};
extern Stats g_stats;
/// The commonest unsupported instructions that ended regions since the last call (then reset).
std::string StopReport();
/// Time split of the ARM work and the JitRunOne classes since the last call (then reset).
std::string TimeReport();
/// Why blocks stayed with tier 1 (first unsupported IR op) since the last call (then reset).
std::string Tier2Report();
/// Classes of instructions handed back to dyncom (JitRunOne's third argument)
enum OneClass : u32 {
    OneVfpData, OneVfpMove, OneVfpLdSt, OneCp15, OneExclusive, OneMultiply, OneDspMul, OneSat,
    OneMrs, OneRegShift, OneDual, OneMedia, OneClrex, OneOther, OneVfpCdpDirect, OneClassCount
};
/// Time base (PPC): 32-bit tick count for intervals; 0 elsewhere
inline u32 Tick() {
#if defined(CITRA_JIT_PPC32)
    u32 t;
    asm volatile("mftb %0" : "=r"(t));
    return t;
#else
    return 0;
#endif
}

class Jit {
public:
    explicit Jit(ARMul_State& cpu);
    ~Jit();

    struct Slot {
        u32 pc = 0xffffffff;
        u16 hits = 0;
        u8 state = 0; // 0 counting, 1 compiled, 2 not compilable
        u8 n = 0;     // instructions in the region
        u16 stop = 0; // Stats::stops key of the unsupported instruction after it (0: none)
        RegionFn code = nullptr;
        u32* body = nullptr; // entry for linked regions (after the prologue)
#if defined(CITRA_JIT_PPC32)
        u32 pad[3]{}; // 32 bytes: generated code indexes the table with a shift
#endif
    };

    /// The region for pc, compiling it once it is hot; nullptr when dyncom should run.
    const Slot* Lookup(u32 pc) {
        Slot& slot = slots[(pc >> 2) & (SlotCount - 1)];
        if (slot.pc == pc) [[likely]] {
            if (slot.state == 1) {
                if (slot.hits) [[unlikely]]
                    slot.hits = 0; // compiled: hits counts colliding lookups since the last hit
                return &slot;
            }
            if (slot.state == 2 || ++slot.hits < CompileThreshold)
                return nullptr;
            return Compile(slot);
        }
        // A compiled region stays until a colliding PC keeps coming back: evicting it on every
        // collision recompiled most regions over and over (2 of 3 compiles)
        if (slot.state == 1) {
            if (++slot.hits < EvictMisses)
                return nullptr;
            g_stats.evicted++;
        }
        slot = Slot{};
        slot.pc = pc;
        slot.hits = 1;
        return nullptr;
    }

    /// Drops every region (dyncom's cache was cleared, or the code changed). Off the codegen
    /// core (gx2core2: the GPU thread) it only marks the flush; RunPendingFlush does it.
    void Flush();
    /// The emulation thread, before running: a flush requested from another core
    void RunPendingFlush() {
        if (flush_pending) [[unlikely]]
            Flush();
    }

private:
public:
    static constexpr u32 SlotBits = 16;
    static constexpr u32 SlotCount = 1u << SlotBits;

private:
    static constexpr u16 CompileThreshold = 8;
    static constexpr u16 EvictMisses = 32;
    static constexpr u32 MaxRegionInstrs = 32;

    const Slot* Compile(Slot& slot);
    void EmitDispatcher();
    void Link(u32* stub, const Slot& target);

    ARMul_State& cpu;
    std::vector<Slot> slots;
    u32* code_start = nullptr; // this core's slice of the code memory
    u32* code_next = nullptr;
    u32* code_end = nullptr;
    u32* dispatcher = nullptr; // indirect exits: look up the next region, or return
    std::unordered_multimap<u32, u32*> pending; // exits waiting for their target's region
    volatile bool flush_pending = false;          // Flush requested off the codegen core
};

} // namespace ArmJitPPC
