// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// ARM -> PowerPC region JIT in front of the dyncom interpreter (the one public header; its dispatch
// hooks stay inline in dyncom's DISPATCH, arm_dyncom_interpreter.cpp).
// At dyncom's DISPATCH, a hot ARM-mode PC is compiled into a region: the longest run of
// supported instructions from it. A region always executes exactly n instructions, so dyncom
// runs it only when its remaining budget covers n, which keeps ticks and stop points identical.
//
// Modules (jit_ppc/): emitter/ (PPC encoder, code memory), translate/ (ARM -> PPC per instruction
// family), regions/ (slot table, compile, linking, flush), fastmem/ (window, sites, fault handler),
// diag/ (measurement: samplers, reports; diag/jit_diag.h), jit_keys.cpp (keys).

#pragma once

namespace Common {
class FeatureKeys;
}

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "common/common_types.h"

struct ARMul_State;

// 32-bit PowerPC host (devkitPPC defines only __PPC__; Linux GCC also __powerpc__)
#if (defined(__powerpc__) || defined(__PPC__)) && !defined(__powerpc64__) && !defined(__PPC64__)
#define CITRA_JIT_PPC32 1
#endif

namespace ArmJitPPC {

/// The JIT's feature switches (jit, jitv*, jitcb, jitfwd, jitldm, jitcold, jitsched, c5,
/// jitsb, measurement keys)
void ApplyKeys(const Common::FeatureKeys& keys);

/// Set by the frontend before the CPU cores are created (battery key jit=1, or a "jit" file).
extern bool g_enabled;

/// Console bisect switches (battery key jitdiag=N): 1 compile but never run generated code,
/// 2 no region linking, 4 no inline dispatcher, 8 trace compiles/runs to g_trace.
enum : u32 { DiagNoExec = 1, DiagNoLink = 2, DiagNoDispatch = 4, DiagTrace = 8 };
extern u32 g_diag;
/// Raw line sink for DiagTrace (the frontend's UDP sender; must not lock or allocate).
extern void (*g_trace)(const char* line, int len);
/// DiagTrace around the first runs of generated code (dyncom calls it; after: ran >= 0).
void TraceRun(u32 pc, const void* code, int ran);

/// Runs a region (and the regions it links to) within budget; returns the instructions run.
using RegionFn = u32 (*)(ARMul_State* cpu, u32 budget);

struct Stats {
    u64 compiled = 0, failed = 0, code_bytes = 0, runs = 0, instrs = 0, flushes = 0, flush_skips = 0, total = 0, via_dyncom = 0, links = 0;
    u64 interp[2] = {}; // dyncom-run instructions: ARM, Thumb
    u64 evicted = 0;     // compiled regions dropped by a slot-table collision (recompiled later)
    u64 thumb_compiled = 0; // jitthumb: regions compiled from Thumb code
    u64 tier1_code = 0, tier1_instrs = 0; // bytes and ARM instructions compiled (code quality)
    u64 write_leaks = 0; // JIT code about to run with the code area still writable (a bug; repaired)
    // Time base ticks (PPC hosts): in InterpreterMainLoop, in region code (JitRunOne included),
    // and per class of instruction handed back to dyncom (JitRunOne calls and their ticks)
    u64 arm_ticks = 0, region_ticks = 0;
    // C1 ledger: memory slow paths called from region code (Read*/Write*), and Compile
    u64 slow_calls = 0, slow_ticks = 0, compile_calls = 0, compile_ticks = 0;
    // C1 slow-path breakdown: by the page's type (PageType 0-3), misaligned, and ticks per kind
    u64 slow_kind_calls[6] = {}, slow_kind_ticks[6] = {};
    // by region (0 DSP RAM, 1 VRAM, 2 linear heap, 3 other) x (0 read, 1 write)
    u64 slow_region_calls[5][2] = {}, slow_region_ticks[5][2] = {}; // 4: heap with a valid page pointer
    u64 one_calls[16] = {}, one_ticks[16] = {};
    // JitVfpCdp per operation (CdpKey: double, opc, bit 6, and for opc 7 bits 16-19 and 7)
    u32 cdp_calls[1024] = {};
    u64 cdp_ticks[1024] = {};
    u32 cdp_why[5] = {}; // fast-path ops (VADD/VSUB/VMUL.F32) here: zero, denormal, inf/NaN input, short vector, else
    u32 cdp_mla[4] = {}; // VMLA family .F32 here: a zero factor, a zero accumulator, all normal, other
    // Why regions stop: by instruction bits 20-27 plus bits 4 and 7 (an example word each)
    u32 stops[1024] = {};
    u32 stop_example[1024] = {};
};
extern Stats g_stats;
/// JitVfpCdp's operation key for cdp_calls/cdp_ticks
inline u32 CdpKey(u32 inst) {
    const u32 opc = ((inst >> 21) & 4) | ((inst >> 20) & 2) | ((inst >> 20) & 1);
    const u32 ext = opc == 7 ? (((inst >> 16) & 0xf) << 1) | ((inst >> 7) & 1) : 0;
    return (((inst >> 8) & 1) << 9) | (opc << 6) | (((inst >> 6) & 1) << 5) | ext;
}
/// The commonest unsupported instructions that ended regions since the last call (then reset).
std::string StopReport();
/// Time split of the ARM work and the JitRunOne classes since the last call (then reset).
std::string TimeReport();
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

/// Set by the DSI handler when hot-fault fastmem sites wait for a recompile (fastmem/sites.h)
extern volatile u32 g_fm_epoch;

struct RegionCode;

class Jit {
public:
    explicit Jit(ARMul_State& cpu);
    ~Jit();
    /// jitdup=1 (pa28): how often guest instructions were compiled into more than one region (regions
    /// overlap: each entry PC compiles its own straight-line run), over all JITs
    static std::string DupReport();

    struct Slot {
        u32 pc = 0xffffffff; // the key: the PC, | 1 for a Thumb region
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

    /// A region's key: its PC, | 1 for Thumb code (ARM PCs are word-aligned). ARM keys index the
    /// table by pc >> 2, as the inline dispatcher does; Thumb keys by pc >> 1 in the other half's
    /// order, so ARM and Thumb code at nearby addresses rarely share a slot
    static u32 SlotIndex(u32 key) {
        return (key & 1 ? (key >> 1) ^ (SlotCount >> 1) : key >> 2) & (SlotCount - 1);
    }

    /// dispstat: the slot state for a key without counting (0 cold, 1 compiled, 2 not compilable, 3 another key)
    u8 PeekState(u32 key) const {
        const Slot& s = slots[SlotIndex(key)];
        return s.pc == key ? s.state : 3;
    }
    /// Tests: why a key's region stopped where it did (Slot::stop), 0xffff for another key
    u32 SlotStop(u32 key) const {
        const Slot& s = slots[SlotIndex(key)];
        return s.pc == key ? s.stop : 0xffff;
    }
    /// Tests: the code emitted since the last flush (dispatcher included)
    const u32* CodeBegin() const {
        return code_start;
    }
    const u32* CodeEnd() const {
        return code_next;
    }
    /// The region for a key (pc, | 1 in Thumb state), compiling it once it is hot; nullptr when dyncom should run.
    const Slot* Lookup(u32 key) {
        Slot& slot = slots[SlotIndex(key)];
        if (slot.pc == key) [[likely]] {
            if (slot.state & 1) { // compiled region or function unit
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
        if (slot.state & 1) {
            if (++slot.hits < EvictMisses)
                return nullptr;
            g_stats.evicted++;
        }
        slot = Slot{};
        slot.pc = key;
        slot.hits = 1;
        return nullptr;
    }

    /// Drops every region (dyncom's cache was cleared, or the code changed). Off the codegen
    /// core (gx2core2: the GPU thread) it only marks the flush; RunPendingFlush does it.
    void Flush();
    /// Tests: drop every region and every slot mark (Flush keeps cold counters and not-compilable
    /// marks when no code was compiled since the last flush)
    void Clear() {
        code_empty = nullptr;
        Flush();
    }
    /// The emulation thread, before running: a flush requested from another core
    void RunPendingFlush() {
        if (flush_pending) [[unlikely]]
            Flush();
        if (g_fm_epoch != fm_epoch_seen) [[unlikely]]
            FastmemRecompile();
    }
    /// F6: hot-fault fastmem sites queued by the DSI handler -> checked path, recompile
    void FastmemRecompile();

    static constexpr u32 SlotBits = 18;
    static constexpr u32 SlotCount = 1u << SlotBits;
    static constexpr u32 MaxRegionInstrs = 32;

private:
    static constexpr u16 CompileThreshold = 8;
    static constexpr u16 EvictMisses = 32;

    // regions/compile.cpp
    const Slot* Compile(Slot& slot);
    bool CanCompile(Slot& slot);
    void LinkExits(Slot& slot, std::vector<std::pair<u32*, u32>>& links);
    // regions/linking.cpp
    void EmitDispatcher();
    void Link(u32* stub, const Slot& target);

    ARMul_State& cpu;
    std::vector<Slot> slots;
    u32* code_start = nullptr; // this core's slice of the code memory
    u32* code_next = nullptr;
    // code_next right after the dispatcher (empty code area): a Flush with nothing compiled since
    // the last one is skipped (ldr:ro relocations invalidate once per patched word)
    u32* code_empty = nullptr;
    u32* code_end = nullptr;
    u32* dispatcher = nullptr; // indirect exits: look up the next region, or return
    u32* dispatcher_end = nullptr;
    std::unordered_multimap<u32, u32*> pending; // exits waiting for their target's region
    volatile bool flush_pending = false;          // Flush requested off the codegen core
    u32 fm_epoch_seen = 0;                        // last g_fm_epoch this JIT patched sites for
};

} // namespace ArmJitPPC

#include "core/arm/dyncom/jit_ppc/diag/jit_diag.h"
