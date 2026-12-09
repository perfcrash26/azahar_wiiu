// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// P4: ARM -> PowerPC region JIT in front of the dyncom interpreter.
// At dyncom's DISPATCH, a hot ARM-mode PC is compiled into a region: the longest run of
// supported instructions from it. A region always executes exactly n instructions, so dyncom
// runs it only when its remaining budget covers n, which keeps ticks and stop points identical.

#pragma once

namespace Common {
class FeatureKeys;
}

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

/// The JIT's feature switches (jit, jitv*, jitcb, jitfwd, jitldm, jitcold, jitsched, c5, tier2,
/// jitsb, measurement keys)
void ApplyKeys(const Common::FeatureKeys& keys);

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
/// VCMP(E).F32 natively (non-NaN operands): jitvcmp=1
extern bool g_vfp_cmp;
/// VMLA family .F32 natively in its exact cases (a zero factor or accumulator): jitvmla=1
extern bool g_vfp_mla;
/// VCVT.F32.S32/U32 (round to nearest) and VCVT.S32/U32.F32 (toward zero) natively: jitvcvt=1
extern bool g_vfp_cvt;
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
    u64 compiled = 0, failed = 0, code_bytes = 0, runs = 0, instrs = 0, flushes = 0, flush_skips = 0, total = 0, via_dyncom = 0, links = 0;
    u64 interp[2] = {}; // dyncom-run instructions: ARM, Thumb
    u64 evicted = 0;     // compiled regions dropped by a slot-table collision (recompiled later)
    u64 tier2 = 0, tier2_instrs = 0; // regions (and their instructions) built by the tier-2 backend
    u64 tier2_code = 0, tier1_code = 0, tier1_instrs = 0; // bytes and instructions per tier (code quality)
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

/// F6: set by the DSI handler when hot-fault fastmem sites wait for a recompile
extern volatile u32 g_fm_epoch; // F6: bumped when hot-fault sites wait for a recompile

class Jit {
public:
    explicit Jit(ARMul_State& cpu);
    ~Jit();
    /// jitdup=1 (pa28): how often guest instructions were compiled into more than one region (regions
    /// overlap: each entry PC compiles its own straight-line run), over all JITs
    static std::string DupReport();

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

    /// dispstat: the slot state for pc without counting (0 cold, 1 compiled, 2 not compilable, 3 another pc)
    u8 PeekState(u32 pc) const {
        const Slot& s = slots[(pc >> 2) & (SlotCount - 1)];
        return s.pc == pc ? s.state : 3;
    }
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
        if (g_fm_epoch != fm_epoch_seen) [[unlikely]]
            FastmemRecompile();
    }
    /// F6: hot-fault fastmem sites queued by the DSI handler -> checked path, recompile
    void FastmemRecompile();

private:
public:
    static constexpr u32 SlotBits = 18;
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
    // code_next right after the dispatcher (empty code area): a Flush with nothing compiled since
    // the last one is skipped (ldr:ro relocations invalidate once per patched word)
    u32* code_empty = nullptr;
    u32* code_end = nullptr;
    u32* dispatcher = nullptr; // indirect exits: look up the next region, or return
    u32* dispatcher_end = nullptr;
    std::unordered_multimap<u32, u32*> pending; // exits waiting for their target's region
    volatile bool flush_pending = false;          // Flush requested off the codegen core
    u32 fm_epoch_seen = 0;                        // F6: last g_fm_epoch this JIT recompiled for

public:
    // Code map for the PC sampler (jitmap=1): regions in code order (the slice fills upward, a
    // flush empties it), per ARM instruction its first word (from the body) and class. The
    // sampler interrupts this thread on its own core, so a record counts only once complete.
    struct MapRegion {
        const u32* code;  // prologue
        const u32* body;  // after the prologue (linked regions enter here)
        const u32* tail;  // exits and epilogue
        const u32* end;
        u32 guest;        // ARM PC of the first instruction
        u32 first;        // index of its first instruction in map_instrs
        u32 cat_first;    // jitcatmap: its first category mark in map_cats
        u16 cat_n;        // jitcatmap: marks
        u16 n;            // instructions mapped (0: tier 2, not mapped)
    };
    bool Classify(u32 host_pc, int& kind, int& cls, u32& guest) const;

private:
    MapRegion* map = nullptr;
    // I1/I2 (battery key jitcount=1, Cemu measurement): per-region execution counts and sizes
    struct CountState* counts = nullptr;
    void CountFold(bool keep = false);
    friend void CountReportWindow();
    friend void BenchRun(ARMul_State* cpu);
    u32* map_instrs = nullptr; // (word offset from body << 8) | class
    u32 map_cap = 0, map_instr_cap = 0, map_instr_next = 0;
    u32* map_cats = nullptr; // jitcatmap: (word offset from the region's code << 8) | word category
    u32 map_cat_cap = 0, map_cat_next = 0;
    volatile u32 map_count = 0;
};

/// ARM instruction classes for the sampler's JIT attribution
enum ArmClass : int {
    ClsDp, ClsDpImm, ClsMul, ClsLdSt, ClsLdStX, ClsLdm, ClsB, ClsBx, ClsVfp, ClsVfpLdSt, ClsVfpMov,
    ClsSwi, ClsCp15, ClsMedia, ClsMisc, ClsUncond, ClsCount
};
int ClassOf(u32 inst);
/// battery key jitmap=1: keep the code map (before the CPU cores are created)
extern bool g_code_map;
/// battery key jitcatmap=1 (with jitmap=1): the sampler splits region-body samples by word category
/// (work / flags / exit / address / hand-back / condition, guest-state loads and stores apart)
extern bool g_cat_map;
/// battery key jitldm=1: LDM/STM and VLDM/VSTM with one page check per instruction (C1)
extern bool g_fast_ldm;
/// battery key jitldcount=1: count single loads/stores at run time by base register (C2a):
/// [kind * 2 + store], kinds SP, PC, other first use in the region, other reused
constexpr u32 LdStKinds = 8;
extern bool g_ldst_count;
extern u32 g_ldst_runs[LdStKinds];
/// battery key fmcount=1 (C4 step 1, Cemu): JIT data accesses counted per 128 KB guest block
/// (words; inline counter per access, slow). Read and reset by the frontend per frame.
constexpr u32 FmBlocks = 0x8000;
extern bool g_fmcount;
extern u32 g_fm_counts[FmBlocks];
/// C4 fastmem: slow stub for a faulting window access (0 = not a JIT site); fault counters
u32 SiteFind(u32 pc);
void SiteAdd(const u32* site, const u32* stub, u32 pc);
extern u32 g_site_count, g_fm_faults, g_fm_unknown, g_fm_flushes;
extern std::unordered_map<u32, u32> g_slow_pages;
extern std::unordered_map<u32, u32> g_slow_callers; // C1 (ledger=1 + jitmap=1): guest PC of heap slow calls
/// jitcount: fold and report the counts so far, then start a new window (the exit report can be lost)
void CountReportWindow();
/// H1 isolation harness (battery key jitbench=<jitcount window>, needs jitcount=1). At that 5 s window
/// the 48 hottest regions (executed PPC) are chosen; for ~3 s every region runs alone (budget = its
/// size) so a target's entry state can be captured and its in-game time per run measured; then each
/// captured region is replayed alone: warm, L1-I emptied (icbi), L1-D emptied (64 KB read), both,
/// and cold (4 MB read). Replays repeat guest stores, so the run ends after the report (g_bench_done).
extern int g_bench;
extern volatile int g_bench_phase; // 1: capture
extern bool g_bench_done;
extern std::string g_bench_var; // jitbenchvar: code-generation variants to time (H1)
void BenchBefore(ARMul_State* cpu);
void BenchAfter(ARMul_State* cpu, u32 pc, u32 ran, u32 ticks);
void BenchRun(ARMul_State* cpu);
extern u32 g_fm_fault_ticks;
extern bool g_ledger_detail; // ledger=1: slow-path breakdown by page type and top pages (C1) // C1: time base ticks one fastmem fault costs (self-test, 0 = not measured)
u32 NoFastCount();
/// battery key jitdump=<hex pc>,...: log (JITDUMP) the ARM and PPC words of regions covering them
extern std::string g_dump;
/// battery key jitcold=1: memory slow paths after the epilogue, fast paths fall through (C2b)
extern bool g_cold;
/// battery key jithoist=1 (Bet A spike, pa15): a region's first-use guest-register loads are
/// emitted together at its body entry (overlapping their load-use stalls)
extern bool g_hoist;
extern u32 g_pad;
extern bool g_pad_skip;
extern u32 g_fm_reg;
/// jitfmmask=1: fastmem accesses mask the address to the 1 GB window instead of testing it (no branch)
extern bool g_fm_mask;
/// jitfmchk=1: a fastmem site's stub (entered on faults and from patched hot sites) does a page-table
/// access first; only pages without a host pointer or misaligned accesses call the C++ slow path
extern bool g_fm_check;
extern bool g_jit_dup;
/// dispstat=1 (pa31): C++ dispatch round trips: why each one did not stay in generated code, what ran in
/// between, their cost, and the guest PCs they land on (DISPSTAT lines per stats window)
extern bool g_dispstat;
void DispStat(u32 pc, u32 reason, bool thumb);
void DispRegionReturn(u64 num_instrs);
void DispRegionEnter(u64 num_instrs);
std::string DispReport();
/// jitvcold=1: VFP fallback calls out of line (the cold area after the region), not between fast paths
extern bool g_vfp_cold;
/// jitvaddr=1: single-word VLDR/VSTR address computed in one instruction (no MADDR moves)
extern bool g_vfp_addr;
/// threadtime=1 (Bet C items 23/24): core-1 time and sync SVCs per guest thread, every 5 s
extern bool g_thread_time;
void ThreadSvc(u32 tid, u32 svc);
extern void (*g_thread_svc_hook)(u32 svc);
/// battery key jitfwd=1 (C8h): data processing reads its operands from, and writes its result
/// and flags into, the cached host registers directly (no mr through r4/r5/r8; p53: `or` was
/// 10.5% of ARM time)
extern bool g_fwd;
/// battery key c5=<hex mask> (C5): guest registers (bits 0-15) and flags N/Z/C/V (bits 16-19)
/// held in fixed host registers across linked regions; 0 = off. At most 6 (the cache pool is 12)
extern u32 g_fixed;
/// battery key jitcb=1 (J0): conditional B/BL/BX/BLX test the cached flags instead of flushing the
/// guest cache and reading the flags from memory
extern bool g_cached_branch;
/// jitsched: memory checks scheduled around the page-table load (pointer tested in cr1)
extern bool g_sched_lookup;
/// battery key jitsb=1 (C7d step 2, superblocks): a conditional B/BL/BX (J0's cached branch) no
/// longer ends the region: the taken path leaves (giving back the budget of the instructions it
/// skips), the not-taken path goes on with the guest cache intact. Regions stay contiguous.
extern bool g_superblock;
/// battery key vmlahw=1 (V1): all-normal VMLA family natively with ARM's non-fused semantics
/// (product rounded, then the sum, as a real 3DS) instead of dyncom's JitVmlaNormal steps (which
/// keep extra product precision); changes results by 1 ulp in ~15-27% of VMLAs (new baselines)
extern bool g_vmla_hw;
extern bool g_vfp_relaxed;
extern bool g_vfp_relaxed_ni;
extern bool g_vfp_relaxed_mla;
/// battery key jitcount=1 (I1/I2, Cemu measurement): every region counts its runs; at a flush and
/// at exit, JITCOUNT lines give executed PPC instructions per executed ARM instruction (by class,
/// by kind of PPC instruction, by opcode), the top regions, and self/2-region loops
extern bool g_count;
/// I3 (jitcount): a block dyncom runs, by reason (0 no JIT, 1 Thumb, 2 no compiled region for the
/// PC, 3 a region longer than the budget left), and by PC
void CountFallback(u32 pc, u32 why, u32 inst);

} // namespace ArmJitPPC
