// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Every compiled instruction follows the dyncom handler it replaces, including its order of
// effects (address writeback before the access, the value STR reads after writeback, ...).
// Anything else ends the region and dyncom runs it.

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <mutex>
#include <set>
#include <vector>
#include <fmt/format.h>
#include "common/assert.h"
#include "common/logging/log.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/wiiu_fastmem.h"
#if defined(__WIIU__)
#include <coreinit/thread.h>
#include <coreinit/time.h>
#endif
#include "core/arm/dyncom/jit_ppc/code_memory.h"
#include "common/wiiu_perf.h"
#include "common/wiiu_home.h"
#include "core/arm/dyncom/jit_ppc/ppc_emitter.h"
#include "core/arm/skyeye_common/armstate.h"
#include <optional>
#include <unordered_map>
#include <unordered_set>
#if defined(__WIIU__)
#include <coreinit/codegen.h>
#include <coreinit/core.h>
#include "core/arm/skyeye_common/vfp/vfp.h"
// tier2.inc (IR backend) uses dynarmic's A32 front end and IR
#include "dynarmic/frontend/A32/FPSCR.h"
#include "dynarmic/frontend/A32/PSR.h"
#include "dynarmic/frontend/A32/a32_location_descriptor.h"
#include "dynarmic/frontend/A32/a32_types.h"
#include "dynarmic/frontend/A32/translate/a32_translate.h"
#include "dynarmic/frontend/A32/translate/translate_callbacks.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/cond.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/opt/passes.h"
#include "dynarmic/ir/terminal.h"
#endif
#include "core/memory.h"

// dyncom (arm_dyncom_interpreter.cpp): the exact fallback for instructions without native code
bool JitTranslateOne(ARMul_State* cpu, u32 pc, u32* offset);
void JitRunOne(ARMul_State* cpu, u32 offset, u32 cls);
void JitVfpCdp(ARMul_State* cpu, u32 inst);
bool JitVmlaNormal(ARMul_State* state, u32 inst); // vfpsingle.cpp

namespace ArmJitPPC {

bool g_enabled = false;
u32 g_diag = 0;
bool g_vfp_ldst = false;
bool g_vfp_cdp = false;
bool g_vfp_move = false;
bool g_vfp_fast = false;
bool g_vfp_cmp = false;
bool g_vfp_mla = false;
bool g_vfp_cvt = false;
bool g_tier2 = false;
u32 g_tier2_opt = 0x1eff;
bool g_fptest = false;
bool g_code_map = false;
bool g_cat_map = false;
bool g_hoist = false;
u32 g_pad = 0;          // jitpad=N: N nops after each guest instruction (code-size sensitivity test)
bool g_pad_skip = false; // jitpadskip=1: a branch over the pad (size without the executed nops)
u32 g_fm_reg = 0; // jitfmreg=1: the fastmem base in r25 (pool of 11) instead of reloaded per access; 2: pool of 11 only (Cemu test)
bool g_fm_mask = false; // jitfmmask=1: fastmem address = guest address & 0x3FFFFFFF, no alignment / range branch (pa22: misaligned brx accesses never trap on Espresso)
bool g_fm_check = false; // jitfmchk=1: fastmem stubs (faults, patched hot sites) try a page-table access before the C++ slow path
bool g_jit_dup = false; // jitdup=1: JITDUP line (guest instructions compiled into several regions)
bool g_fast_ldm = false;
bool g_ldst_count = false;
bool g_fmcount = false;
u32 g_fm_counts[FmBlocks];

// C4 fastmem: each JIT access through the window (a "site") and the slow stub that redoes it with
// the checked path; the DSI handler (fault in the window) resumes there. Open addressing, keys =
// site addresses (0 = empty); written by the compiling (emulation) thread, read by the handler on
// the same thread. Cleared with the code cache.
// One table per JIT code slice (the emulated cores each have a JIT and a slice): a JIT's flush
// clears only its own sites (a shared table lost the other JIT's live sites -> unknown faults, p87).
// Sites outside every slice (the init self-test probe) go into a small fixed list.
constexpr u32 SiteBits = 17, SiteCount = 1u << SiteBits, MaxSlices = 2, MiscSites = 8;
struct SiteTable {
    u32 lo = 0, hi = 0, count = 0;
    u32 key[SiteCount], stub[SiteCount], pc[SiteCount];
    u16 hits[SiteCount];
};
SiteTable g_sites[MaxSlices];
u32 g_misc_key[MiscSites], g_misc_stub[MiscSites];
u32 g_site_count = 0;
u32 g_fm_faults = 0, g_fm_unknown = 0;
// F6: sites that keep faulting (blocks that stay unmapped: rasterizer-cached, VRAM, other buffers)
// go to the checked path. The DSI handler queues the site after HotFaults faults; the emulation
// thread (RunPendingFlush) rewrites that one instruction into a branch to the site's slow stub
// (the stub redoes the access with the checked path and continues after the site, as after a
// fault) and remembers the guest PC (g_nofast: later compiles use the checked path there).
constexpr u16 HotFaults = 16;
constexpr u32 NoFastQueue = 4096;
struct HotSite {
    u32 site, stub, pc;
};
HotSite g_nofast_queue[NoFastQueue];
u32 g_nofast_queued = 0;
volatile u32 g_fm_epoch = 0;
u32 g_fm_flushes = 0;
u32 g_fm_fault_ticks = 0;
bool g_ledger_detail = false;
std::unordered_set<u32> g_nofast; // guest PCs compiled with the checked path
SiteTable* SiteTableFor(u32 addr) {
    for (auto& t : g_sites)
        if (t.hi && addr >= t.lo && addr < t.hi)
            return &t;
    return nullptr;
}
void SiteRegisterSlice(const u32* lo, const u32* hi) {
    for (auto& t : g_sites)
        if (!t.hi) {
            t.lo = static_cast<u32>(reinterpret_cast<std::uintptr_t>(lo));
            t.hi = static_cast<u32>(reinterpret_cast<std::uintptr_t>(hi));
            return;
        }
}
// Room left in the table for code at `addr` (a fuller table: the JIT emits checked accesses)
bool SiteRoom(const u32* addr) {
    const SiteTable* t = SiteTableFor(static_cast<u32>(reinterpret_cast<std::uintptr_t>(addr)));
    return t && t->count < SiteCount * 7 / 10;
}
void SiteAdd(const u32* site, const u32* stub, u32 pc) {
    const u32 k = static_cast<u32>(reinterpret_cast<std::uintptr_t>(site));
    const u32 v = static_cast<u32>(reinterpret_cast<std::uintptr_t>(stub));
    SiteTable* t = SiteTableFor(k);
    if (!t) {
        for (u32 i = 0; i < MiscSites; i++)
            if (g_misc_key[i] == k || !g_misc_key[i]) {
                g_misc_stub[i] = v;
                g_misc_key[i] = k;
                return;
            }
        return;
    }
    for (u32 h = (k >> 2) & (SiteCount - 1), n = 0; n < SiteCount; n++, h = (h + 1) & (SiteCount - 1)) {
        if (t->key[h] == k || !t->key[h]) {
            t->stub[h] = v;
            t->pc[h] = pc;
            t->hits[h] = 0;
            if (!t->key[h]) {
                t->key[h] = k;
                t->count++;
                g_site_count++;
            }
            return;
        }
    }
}
u32 SiteFind(u32 pc) {
    SiteTable* t = SiteTableFor(pc);
    if (!t) {
        for (u32 i = 0; i < MiscSites; i++)
            if (g_misc_key[i] == pc)
                return g_misc_stub[i];
        return 0;
    }
    for (u32 h = (pc >> 2) & (SiteCount - 1), n = 0; n < SiteCount; n++, h = (h + 1) & (SiteCount - 1)) {
        if (t->key[h] == pc) {
            // (exception context, on the emulation thread: plain stores)
            if (++t->hits[h] == HotFaults && g_nofast_queued < NoFastQueue) {
                g_nofast_queue[g_nofast_queued++] = {pc, t->stub[h], t->pc[h]};
                g_fm_epoch++;
            }
            return t->stub[h];
        }
        if (!t->key[h])
            return 0;
    }
    return 0;
}
// A JIT's flush: only its own slice's sites
void SiteClear(const u32* code_start) {
    SiteTable* t = SiteTableFor(static_cast<u32>(reinterpret_cast<std::uintptr_t>(code_start)));
    if (!t)
        return;
    std::memset(t->key, 0, sizeof(t->key));
    g_site_count -= t->count;
    t->count = 0;
}
bool g_superblock = false;
std::string g_dump;
bool g_cold = false;
u32 g_disp_count[2] = {}; // Bet A item 4: dispatcher hits, misses (jitcount)
bool g_vfp_cold = false;
bool g_vfp_addr = false;
bool g_thread_time = false;
void (*g_thread_svc_hook)(u32 svc) = nullptr;
void ThreadSvc(u32, u32 svc) {
    if (g_thread_svc_hook)
        g_thread_svc_hook(svc);
}
bool g_fwd = false;
u32 g_fixed = 0;
bool g_cached_branch = false;
bool g_sched_lookup = false;
bool g_vmla_hw = false;
bool g_vfp_relaxed = false;
bool g_vfp_relaxed_ni = false;
bool g_vfp_relaxed_mla = false;
bool g_count = false;
u32 g_ldst_runs[LdStKinds] = {};
void (*g_trace)(const char* line, int len) = nullptr;
Stats g_stats;

int ClassOf(u32 inst) {
    if ((inst >> 28) == 0xF)
        return ClsUncond;
    const u32 cp = (inst >> 8) & 0xF;
    const bool vfp = cp == 10 || cp == 11;
    switch ((inst >> 25) & 7) {
    case 0:
        if ((inst & 0x90) == 0x90) // multiplies, SWP/LDREX/STREX, halfword/dual loads and stores
            return ((inst & 0x60) == 0 && !(inst & (1u << 24))) ? ClsMul : ClsLdStX;
        if ((inst & 0x01900000) == 0x01000000) {
            const u32 bx = inst & 0x0FFFFFF0;
            return (bx == 0x012FFF10 || bx == 0x012FFF30) ? ClsBx : ClsMisc;
        }
        return ClsDp;
    case 1:
        if ((inst & 0x01900000) == 0x01000000) // MOVW/MOVT, MSR immediate
            return (inst & (1u << 21)) ? ClsMisc : ClsDpImm;
        return ClsDpImm;
    case 2:
        return ClsLdSt;
    case 3:
        return (inst & 0x10) ? ClsMedia : ClsLdSt;
    case 4:
        return ClsLdm;
    case 5:
        return ClsB;
    case 6:
        if (!vfp)
            return ClsMisc;
        return (inst & 0x0FE00000) == 0x0C400000 ? ClsVfpMov : ClsVfpLdSt;
    default:
        if (inst & (1u << 24))
            return ClsSwi;
        if (vfp)
            return (inst & 0x10) ? ClsVfpMov : ClsVfp;
        return cp == 15 ? ClsCp15 : ClsMisc;
    }
}

namespace {
// jitcatmap: the sampler's classes are word categories (Compiler::WordCat order), then guest-state
// loads/stores outside exits and in exits
constexpr int CatClasses = 8;
const char* const cat_class_names[CatClasses] = {"work",  "flags", "exit",       "address",
                                                 "handback", "cond", "state-ldst", "exit-state"};
const char* const class_names[ClsCount] = {"dp",   "dpimm", "mul",  "ldst",  "ldstx", "ldm",
                                           "b",    "bx",    "vfp",  "vldst", "vmov",  "swi",
                                           "cp15", "media", "misc", "uncond"};

} // namespace

// --- I1/I2: translation size and loops (jitcount=1) ---
struct CountRegion {
    u32 pc;
    u16 n;
    bool loop; // links back to its own start
    const u32* body;
    const u32* end;
    u32 target[2];
    u32 cls_n[ClsCount], cls_w[ClsCount];
    u32 slow_words = 0; // inline slow paths inside [body, end), not counted
    u16 flag_set[4] = {}, flag_dead_in[4] = {}, flag_dead_out[4] = {}; // N Z C V (C7b potential)
    // G3 spike (VFP in FPRs): VFP data ops; S-register reads and how many read a value already
    // loaded or computed in this region; writes and how many are overwritten before any read or
    // region end; data ops per run of back-to-back VFP instructions (1, 2-3, 4-7, 8+); op kinds
    u16 vfp_ops = 0, vfp_reads = 0, vfp_reads_known = 0, vfp_writes = 0, vfp_writes_dead = 0;
    u16 vfp_runs[4] = {}, vfp_kind[10] = {};
    u8 end_kind = 0; // EndKind: why the region ended (superblock potential)
    std::vector<std::pair<const u32*, const u32*>> slow;
    // Bet A item 1: word categories from the emitter (pointer -> category from there on)
    std::vector<std::pair<const u32*, u8>> cat_marks;
    u16 n_spill = 0, n_evict = 0, n_first_load = 0, n_wb_store = 0, n_wb_calls = 0, n_carry_in = 0,
        n_cond_cached = 0, n_cond_uncached = 0, n_cond_branch = 0; // Bet A items 3/5/8/9
    std::vector<std::pair<u32, u32>> exits; // Bet A item 6: (exit counter id, target pc)
};
struct CountState {
    static constexpr u32 Max = 1u << 16;
    std::vector<CountRegion> regions;
    std::unique_ptr<u32[]> table{new u32[Max]()};
    // Bet A item 6: a counter per direct exit (region -> known target), reset with the regions
    static constexpr u32 ExitMax = 1u << 18;
    std::unique_ptr<u32[]> exit_table{new u32[ExitMax]()};
    u32 exit_next = 0;
};
extern bool g_bench_stamp;
extern u32 g_bench_ts[2];
namespace {
// H1: mftb r0; g_bench_ts[k] = r0 (r0/r12 are free at a body entry and before an exit to C++)
void BenchStamp(Emitter& e, int k) {
    e.Emit(0x7C0C42E6); // mftb r0
    e.LoadImm(R12, static_cast<u32>(reinterpret_cast<std::uintptr_t>(&g_bench_ts[k])));
    e.STW(R0, R12, 0);
}
} // namespace
namespace {
enum CountKind { KLookup, KAlign, KAccess, KStateLd, KStateSt, KOther, KCount };
const char* const count_kind_names[KCount] = {"page lookup", "align", "access", "state ld",
                                              "state st", "other"};
struct Folded {
    u32 pc, n, words, loop, target0, target1;
    u64 entries;
    u32 bytes = 0; // whole region code incl. inline slow paths (footprint)
};
// Why a region ended (jitcount, superblock sizing): unconditional direct B, BL (any direct call),
// conditional direct B, indirect (BX, LDR/POP/MOV pc), SVC, 4 KB page end, unsupported
// instruction, code-size cap (jitcold), instruction cap
enum EndKind : u8 { EndB, EndBL, EndBCond, EndIndirect, EndSvc, EndPage, EndUnsupported, EndCold, EndCap, EndKinds };
constexpr const char* EndNames[EndKinds] = {"B", "BL", "Bcond", "indirect", "svc", "page", "unsupported", "codecap", "instrcap"};
struct CountTotals {
    u64 ends[EndKinds] = {}, end_arm[EndKinds] = {};
    u64 entries = 0, arm = 0, ppc = 0;
    u64 lines_hot = 0, lines_packed = 0; // 32-byte lines holding executed words, vs those words packed
    u64 cat_words[6][2] = {}; // Bet A item 1: executed words per category, [1] = guest-state ld/st
    u64 cat_op[6][64 + 1024] = {}; // R1: executed words per category by opcode (op 31: 64 + XO)
    // Bet A items 3/5/8/9: per region run x compile-time counts (write-back: stores per exit path)
    u64 spill = 0, evict = 0, first_load = 0, cond_cached = 0, cond_uncached = 0, cond_branch = 0,
        carry_in = 0;
    double wb_store = 0;
    u64 state_lines = 0; // Bet A item 16: distinct 32-byte lines of ARMul_State a region run touches
    std::unordered_map<u64, u64> edges; // Bet A item 6: (pc << 32 | target) -> direct exits taken
    u64 cls_arm[ClsCount] = {}, cls_ppc[ClsCount] = {};
    u64 kind[KCount] = {};
    u64 op[64 + 1024] = {};
    std::vector<Folded> folded;
} count_totals;
int CountKindOf(u32 w, u32 prev) {
    const u32 op = w >> 26, rd = (w >> 21) & 31, ra = (w >> 16) & 31;
    const u32 sh = (w >> 11) & 31, mb = (w >> 6) & 31, me = (w >> 1) & 31, xo = (w >> 1) & 1023;
    const bool cmp_r6 = (prev >> 26) == 11 && ((prev >> 16) & 31) == 6 && (prev & 0xffff) == 0;
    if ((op == 21 && ra == 6 && sh == 22 && mb == 10 && me == 29) ||
        (op == 31 && rd == 6 && ra == 30 && xo == 23) || (op == 11 && ra == 6 && (w & 0xffff) == 0) ||
        (op == 16 && cmp_r6) || (op == 21 && ra == 7 && sh == 0 && mb == 20 && me == 31) ||
        (op == 31 && rd == 6 && ra == 6 && sh == 7 && xo == 266))
        return KLookup;
    if ((op == 28 && ra == 0 && ((w & 0xffff) == 1 || (w & 0xffff) == 3)) ||
        (op == 16 && (prev >> 26) == 28 && ((prev >> 16) & 31) == 0))
        return KAlign;
    if (op == 31 && ra == 6 &&
        (xo == 534 || xo == 790 || xo == 87 || xo == 662 || xo == 918 || xo == 215))
        return KAccess;
    if ((op == 32 || op == 34 || op == 40) && ra == 31)
        return KStateLd;
    if ((op == 36 || op == 38 || op == 44) && ra == 31)
        return KStateSt;
    return KOther;
}
const char* CountOpName(u32 k) {
    switch (k) {
    case 10: return "cmpli"; case 11: return "cmpi"; case 14: return "addi"; case 15: return "addis";
    case 16: return "bc"; case 18: return "b"; case 20: return "rlwimi"; case 21: return "rlwinm";
    case 24: return "ori"; case 25: return "oris"; case 26: return "xori"; case 28: return "andi.";
    case 29: return "andis."; case 32: return "lwz"; case 36: return "stw"; case 48: return "lfs";
    case 52: return "stfs"; case 59: return "fps"; case 63: return "fpd";
    case 64 + 8: return "subfc"; case 64 + 10: return "addc"; case 64 + 26: return "cntlzw";
    case 64 + 28: return "and"; case 64 + 40: return "subf"; case 64 + 136: return "subfe";
    case 64 + 138: return "adde"; case 64 + 202: return "addze"; case 64 + 266: return "add";
    case 64 + 316: return "xor"; case 64 + 444: return "or"; case 64 + 467: return "mtspr";
    case 64 + 339: return "mfspr"; case 64 + 534: return "lwbrx"; case 64 + 662: return "stwbrx";
    case 64 + 23: return "lwzx"; case 64 + 0: return "cmp"; case 64 + 32: return "cmpl";
    default: return nullptr;
    }
}
// C7b potential: ARM flag use (bits N=8 Z=4 C=2 V=1). Unknown instructions read all (safe).
void FlagUse(u32 inst, u32& rd, u32& wr) {
    rd = wr = 0;
    const u32 cond = inst >> 28;
    static constexpr u32 cond_reads[16] = {4, 4, 2, 2, 8, 8, 1, 1, 6, 6, 9, 9, 13, 13, 0, 0};
    rd |= cond_reads[cond];
    if (cond == 0xf) {
        rd = 15;
        return;
    }
    const u32 op = (inst >> 25) & 7;
    if (op == 0 || op == 1) {
        if (op == 0 && (inst & 0x0fc000f0) == 0x00000090) { // MUL / MLA
            if (inst & (1u << 20))
                wr |= 12;
            return;
        }
        if (op == 0 && (inst & 0x0f8000f0) == 0x00800090) { // UMULL / SMULL family
            if (inst & (1u << 20))
                wr |= 12;
            return;
        }
        if (op == 0 && (inst & 0x90) == 0x90) // halfword / doubleword transfers, swaps
            return;
        const u32 opc = (inst >> 21) & 15;
        const bool s = (inst >> 20) & 1;
        if (!s && opc >= 8 && opc <= 11) { // MRS / MSR / BX / misc
            if ((inst & 0x0fbf0fff) == 0x010f0000)
                rd |= 15; // MRS
            else if ((inst & 0x0db0f000) == 0x0120f000 && (inst & (1u << 19)))
                wr |= 15; // MSR with the flags field
            else if ((inst & 0x0ffffff0) != 0x012fff10 && (inst & 0x0ffffff0) != 0x012fff30 &&
                     (inst & 0x0fff0ff0) != 0x016f0f10)
                rd |= 15; // other misc: unknown
            return;
        }
        const bool logical = opc <= 1 || opc == 8 || opc == 9 || opc >= 12;
        bool shifter_carry = false; // the shifter's carry-out is a new C
        if (op == 1) {
            shifter_carry = ((inst >> 8) & 15) != 0;
        } else if (inst & 0x10) {
            shifter_carry = true; // register shift: C changes unless the amount is 0 (rare)
            rd |= 2;              // ...in which case it keeps C: treat as a read
        } else {
            const u32 amount = (inst >> 7) & 31, type = (inst >> 5) & 3;
            if (type == 3 && amount == 0)
                rd |= 2; // RRX
            shifter_carry = !(type == 0 && amount == 0);
            if (type == 3 && amount == 0)
                shifter_carry = true;
        }
        if (opc == 5 || opc == 6 || opc == 7)
            rd |= 2; // ADC / SBC / RSC
        if (s && ((inst >> 12) & 15) != 15) {
            wr |= 12;
            if (!logical)
                wr |= 3;
            else if (shifter_carry)
                wr |= 2;
        } else if (s) {
            rd |= 15; // S with Rd = PC: CPSR from SPSR, unknown here
        }
        return;
    }
    if (op == 2 || op == 3 || op == 4 || op == 5)
        return; // loads / stores, LDM / STM, B / BL (their condition counted above)
    if (op == 6)
        return; // coprocessor loads / stores (VLDR / VSTR / VLDM / VSTM)
    if ((inst & 0x0fff0f10) == 0x0ef10a10 && ((inst >> 12) & 15) == 15) {
        wr |= 15; // VMRS APSR_nzcv, FPSCR
        return;
    }
    if ((inst & 0x0f000010) == 0x0e000000)
        return; // VFP / coprocessor data processing
    if ((inst & 0x0f000010) == 0x0e000010)
        return; // MCR / MRC / VMOV core <-> VFP (other than the VMRS above)
    rd |= 15; // SWI and anything else: everything live
}
// Flags a successor reads before it overwrites them (up to 16 instructions, straight line)
u32 FlagsLiveAt(Memory::MemorySystem& memory, u32 pc) {
    u32 live = 0, killed = 0;
    for (u32 i = 0; i < 16; i++) {
        u32 rd, wr;
        const u32 inst = memory.Read32(pc + 4 * i);
        FlagUse(inst, rd, wr);
        live |= rd & ~killed;
        killed |= wr;
        if (killed == 15 || (inst & 0x0e000000) == 0x0a000000 || (inst & 0x0ffffff0) == 0x012fff10 ||
            (inst & 0x0ffffff0) == 0x012fff30 || ((inst >> 12) & 15) == 15)
            return live | (15 & ~killed);
    }
    return live | (15 & ~killed);
}
void FlagAnalysis(Memory::MemorySystem& memory, u32 start, u32 n, CountRegion& r) {
    u32 insts[64];
    for (u32 i = 0; i < n && i < 64; i++)
        insts[i] = memory.Read32(start + 4 * i);
    const u32 last = insts[n - 1];
    u32 live_out = 0;
    if ((last & 0x0e000000) == 0x0a000000) {
        const s32 off = static_cast<s32>(last << 8) >> 6;
        live_out |= FlagsLiveAt(memory, start + 4 * (n - 1) + 8 + static_cast<u32>(off));
        if ((last >> 28) != 0xe)
            live_out |= FlagsLiveAt(memory, start + 4 * n);
    } else if ((last & 0x0ffffff0) == 0x012fff10 || (last & 0x0ffffff0) == 0x012fff30 ||
               ((last >> 12) & 15) == 15) {
        live_out = 15; // indirect: unknown
    } else {
        live_out = FlagsLiveAt(memory, start + 4 * n);
    }
    for (int pass = 0; pass < 2; pass++) {
        u32 live = pass == 0 ? 15 : live_out;
        for (int i = static_cast<int>(n) - 1; i >= 0; i--) {
            u32 rd, wr;
            FlagUse(insts[i], rd, wr);
            for (int f = 0; f < 4; f++) {
                const u32 bit = 8u >> f;
                if (!(wr & bit))
                    continue;
                if (pass == 0)
                    r.flag_set[f]++;
                if (!(live & bit))
                    (pass == 0 ? r.flag_dead_in : r.flag_dead_out)[f]++;
            }
            const bool conditional = (insts[i] >> 28) < 0xe;
            live = conditional ? (live | rd) : ((live & ~wr) | rd);
        }
    }
}
// G3 spike: VFP use inside one region (see CountRegion::vfp_*). S registers 0-63 (a D register is
// its two S halves).
enum VfpKind { VkAdd, VkMul, VkMla, VkDiv, VkExt, VkLdr, VkStr, VkLdm, VkStm, VkMov, VkKinds };
constexpr const char* VfpKindNames[VkKinds] = {"vadd/vsub", "vmul/vnmul", "vmla-family", "vdiv", "vext(cvt/cmp/mov/abs/neg/sqrt)",
                                               "vldr", "vstr", "vldm/vpop", "vstm/vpush", "vmov-core"};
constexpr u32 VBits(u32 v, int lo, int hi) {
    return (v >> lo) & ((1u << (hi - lo + 1)) - 1);
}
constexpr u32 VBit(u32 v, int b) {
    return (v >> b) & 1;
}
void VfpAnalysis(Memory::MemorySystem& memory, u32 start, u32 n, CountRegion& r) {
    u64 known = 0;      // S registers holding a value loaded or computed in this region
    u64 unread = 0;     // S registers written and not read since
    int run_ops = -1;   // data ops in the current run of VFP instructions (-1: none)
    const auto end_run = [&] {
        if (run_ops > 0)
            r.vfp_runs[run_ops == 1 ? 0 : run_ops <= 3 ? 1 : run_ops <= 7 ? 2 : 3]++;
        run_ops = -1;
    };
    const auto mask = [](u32 s, bool dbl, u32 count = 1) {
        u64 m = 0;
        for (u32 i = 0; i < count * (dbl ? 2 : 1) && s + i < 64; i++)
            m |= 1ull << (s + i);
        return m;
    };
    const auto read = [&](u64 m) {
        r.vfp_reads += static_cast<u16>(__builtin_popcountll(m));
        r.vfp_reads_known += static_cast<u16>(__builtin_popcountll(m & known));
        unread &= ~m;
    };
    const auto write = [&](u64 m) {
        r.vfp_writes += static_cast<u16>(__builtin_popcountll(m));
        r.vfp_writes_dead += static_cast<u16>(__builtin_popcountll(m & unread));
        unread |= m;
        known |= m;
    };
    for (u32 i = 0; i < n && i < 64; i++) {
        const u32 inst = memory.Read32(start + 4 * i);
        const u32 cp = VBits(inst, 8, 11);
        const bool vfp_cp = (inst >> 28) != 0xf && (cp == 10 || cp == 11);
        const bool dbl = cp == 11;
        const auto sreg = [&](u32 v, u32 bit) { return dbl ? 2 * (v | (bit << 4)) : (v << 1 | bit); };
        if (vfp_cp && VBits(inst, 24, 27) == 0xe && !VBit(inst, 4)) { // data processing
            if (run_ops < 0)
                run_ops = 0;
            run_ops++;
            r.vfp_ops++;
            const u32 opc = (VBit(inst, 23) << 2) | (VBit(inst, 21) << 1) | VBit(inst, 20);
            const u32 d = sreg(VBits(inst, 12, 15), VBit(inst, 22));
            const u32 nn = sreg(VBits(inst, 16, 19), VBit(inst, 7));
            const u32 m = sreg(VBits(inst, 0, 3), VBit(inst, 5));
            if (opc == 7) { // extension ops: one source (Vm), VCMP writes FPSCR only
                r.vfp_kind[VkExt]++;
                const u32 op2 = VBits(inst, 16, 19);
                read(mask(m, dbl));
                if (op2 == 4 || op2 == 5)
                    read(mask(d, dbl)); // VCMP reads Vd
                else
                    write(mask(d, dbl));
                continue;
            }
            r.vfp_kind[opc == 3 ? VkAdd : opc == 2 ? VkMul : opc == 4 ? VkDiv : VkMla]++;
            read(mask(nn, dbl) | mask(m, dbl));
            if (opc <= 1)
                read(mask(d, dbl)); // VMLA family accumulates into Vd
            write(mask(d, dbl));
            continue;
        }
        if (vfp_cp && VBits(inst, 25, 27) == 6) { // VLDR/VSTR/VLDM/VSTM
            if (run_ops < 0)
                run_ops = 0;
            const bool load = VBit(inst, 20);
            const bool single = VBits(inst, 21, 24) == 0 || (VBit(inst, 24) && !VBit(inst, 21)); // P=1,W=0: VLDR/VSTR
            const u32 d = sreg(VBits(inst, 12, 15), VBit(inst, 22));
            const u32 count = single ? 1 : (dbl ? VBits(inst, 0, 7) / 2 : VBits(inst, 0, 7));
            const u64 m = mask(d, dbl, count ? count : 1);
            r.vfp_kind[single ? (load ? VkLdr : VkStr) : (load ? VkLdm : VkStm)]++;
            if (load)
                write(m);
            else
                read(m);
            continue;
        }
        if (vfp_cp && VBits(inst, 24, 27) == 0xe && VBit(inst, 4) && VBits(inst, 21, 23) == 0) { // VMOV core<->S
            if (run_ops < 0)
                run_ops = 0;
            r.vfp_kind[VkMov]++;
            const u64 m = mask(VBits(inst, 16, 19) << 1 | VBit(inst, 7), false);
            if (VBit(inst, 20))
                read(m);
            else
                write(m);
            continue;
        }
        end_run();
    }
    end_run();
}
u64 vfp_total[5], vfp_runs_total[4], vfp_kind_total[VkKinds];

u64 flag_set_total[4], flag_dead_in_total[4], flag_dead_out_total[4];
u64 fallback_why[4];
std::unordered_map<u32, std::pair<u64, u32>> fallback_pcs; // pc -> (blocks, first instruction)

void CountReport() {
    auto& t = count_totals;
    if (!t.arm)
        return;
    LOG_INFO(Core_ARM11,
             "JITCOUNT totals: region runs={} ARM executed={} PPC executed={} -> {:.1f} PPC per ARM, "
             "{:.1f} ARM per region run",
             t.entries, t.arm, t.ppc, double(t.ppc) / t.arm, double(t.arm) / std::max<u64>(t.entries, 1));
    LOG_INFO(Core_ARM11,
             "JITCOUNT code density: per region run {:.1f} cache lines hold its executed words, {:.1f} if packed "
             "({:.0f}% more lines; inline slow paths and fallbacks between hot instructions)",
             t.entries ? double(t.lines_hot) / t.entries : 0.0, t.entries ? double(t.lines_packed) / t.entries : 0.0,
             t.lines_packed ? 100.0 * (double(t.lines_hot) / t.lines_packed - 1) : 0.0);
    {
        static const char* const names[6] = {"work", "flags", "exit", "address", "handback", "cond"};
        u64 all = 0;
        for (const auto& c : t.cat_words)
            all += c[0] + c[1];
        std::string line;
        for (int k = 0; k < 6; k++)
            line += fmt::format(" {} {:.1f}/{:.1f}", names[k],
                                all ? 100.0 * (t.cat_words[k][0] + t.cat_words[k][1]) / all : 0.0,
                                all ? 100.0 * t.cat_words[k][1] / all : 0.0);
        LOG_INFO(Core_ARM11, "JITCOUNT words % (all/state ld-st):{}", line);
        // R1: the opcodes behind each category (% of all executed words), top 10 each
        const auto op_name = [](u32 key) -> std::string {
            static const std::pair<u32, const char*> names[] = {
                {7, "mulli"}, {8, "subfic"}, {10, "cmpli"}, {11, "cmpi"}, {12, "addic"}, {13, "addic."},
                {14, "addi"}, {15, "addis"}, {16, "bc"}, {18, "b"}, {20, "rlwimi"}, {21, "rlwinm"},
                {23, "rlwnm"}, {24, "ori"}, {25, "oris"}, {26, "xori"}, {27, "xoris"}, {28, "andi."},
                {29, "andis."}, {32, "lwz"}, {33, "lwzu"}, {34, "lbz"}, {36, "stw"}, {37, "stwu"},
                {38, "stb"}, {40, "lhz"}, {44, "sth"}, {48, "lfs"}, {50, "lfd"}, {52, "stfs"},
                {54, "stfd"}, {59, "fp-s"}, {63, "fp-d"},
                {64 + 0, "cmp"}, {64 + 8, "subfc"}, {64 + 10, "addc"}, {64 + 11, "mulhwu"},
                {64 + 19, "mfcr"}, {64 + 23, "lwzx"}, {64 + 24, "slw"}, {64 + 26, "cntlzw"},
                {64 + 28, "and"}, {64 + 32, "cmpl"}, {64 + 40, "subf"}, {64 + 60, "andc"},
                {64 + 75, "mulhw"}, {64 + 87, "lbzx"}, {64 + 104, "neg"}, {64 + 124, "nor"},
                {64 + 136, "subfe"}, {64 + 138, "adde"}, {64 + 144, "mtcrf"}, {64 + 151, "stwx"},
                {64 + 202, "addze"}, {64 + 215, "stbx"}, {64 + 235, "mullw"}, {64 + 266, "add"},
                {64 + 279, "lhzx"}, {64 + 316, "xor"}, {64 + 339, "mfspr"}, {64 + 371, "mftb"},
                {64 + 407, "sthx"}, {64 + 444, "or/mr"}, {64 + 467, "mtspr"}, {64 + 512, "mcrxr"},
                {64 + 534, "lwbrx"}, {64 + 536, "srw"}, {64 + 662, "stwbrx"}, {64 + 790, "lhbrx"},
                {64 + 792, "sraw"}, {64 + 824, "srawi"}, {64 + 918, "sthbrx"}, {64 + 922, "extsh"},
                {64 + 954, "extsb"}, {64 + 522, "addco"}, {64 + 778, "addo"}};
            for (const auto& [k, n] : names)
                if (k == key)
                    return n;
            return key >= 64 ? fmt::format("x31/{}", key - 64) : fmt::format("op{}", key);
        };
        for (int k = 0; k < 6; k++) {
            std::vector<std::pair<u64, u32>> ops;
            for (u32 o = 0; o < 64 + 1024; o++)
                if (t.cat_op[k][o])
                    ops.emplace_back(t.cat_op[k][o], o);
            std::sort(ops.rbegin(), ops.rend());
            std::string top;
            for (std::size_t i = 0; i < ops.size() && i < 10; i++)
                top += fmt::format(" {} {:.2f}", op_name(ops[i].second), all ? 100.0 * ops[i].first / all : 0.0);
            LOG_INFO(Core_ARM11, "JITCOUNT ops {}:{}", names[k], top);
        }
    }
    if (t.entries) {
        const double e = double(t.entries), a = double(t.arm);
        LOG_INFO(Core_ARM11,
                 "JITCOUNT per run: 1st loads {:.2f}, exit stores {:.2f}, evict {:.2f} (spill {:.2f}), state lines "
                 "{:.2f}; per 100 ARM: carry rd {:.2f}, cond cached {:.2f} uncached {:.2f}, cond br {:.2f}",
                 t.first_load / e, t.wb_store / e, t.evict / e, t.spill / e, t.state_lines / e, 100 * t.carry_in / a,
                 100 * t.cond_cached / a, 100 * t.cond_uncached / a, 100 * t.cond_branch / a);
    }
    if (!t.edges.empty() && t.entries) { // Bet A item 6: hot links and how chain-like the code is
        std::vector<std::pair<u64, u64>> e;
        std::unordered_map<u32, u64> best_in, all_in;
        u64 direct = 0;
        for (const auto& [k, n] : t.edges) {
            e.emplace_back(n, k);
            direct += n;
            const u32 target = static_cast<u32>(k);
            all_in[target] += n;
            best_in[target] = std::max(best_in[target], n);
        }
        u64 best = 0;
        for (const auto& [target, n] : best_in)
            best += n;
        std::sort(e.rbegin(), e.rend());
        std::string line;
        u64 top20 = 0;
        for (std::size_t i = 0; i < e.size() && i < 20; i++) {
            top20 += e[i].first;
            if (i < 8)
                line += fmt::format(" {:x}>{:x}:{:.1f}", static_cast<u32>(e[i].second >> 32),
                                    static_cast<u32>(e[i].second), 100.0 * e[i].first / t.entries);
        }
        LOG_INFO(Core_ARM11,
                 "JITCOUNT links: direct exits {:.0f}% of entries; top-20 links {:.1f}%; a target's most common "
                 "predecessor {:.0f}% of its direct entries; top (% of entries):{}",
                 100.0 * direct / t.entries, 100.0 * top20 / t.entries, direct ? 100.0 * best / direct : 0.0,
                 line);
    }
    std::string line, line2;
    for (int c = 0; c < ClsCount; c++)
        if (t.cls_arm[c] * 1000 >= t.arm)
            (c < ClsVfp ? line : line2) +=
                fmt::format(" {}:{:.1f}%/{:.1f}ppc", class_names[c], 100.0 * t.cls_arm[c] / t.arm,
                            double(t.cls_ppc[c]) / t.cls_arm[c]);
    LOG_INFO(Core_ARM11, "JITCOUNT by ARM class (share of ARM executed / PPC per ARM):{}", line);
    LOG_INFO(Core_ARM11, "JITCOUNT by ARM class, VFP and other:{}", line2);
    line.clear();
    for (int k = 0; k < KCount; k++)
        line += fmt::format(" {}:{:.1f}%", count_kind_names[k], 100.0 * t.kind[k] / t.ppc);
    LOG_INFO(Core_ARM11, "JITCOUNT executed PPC by kind:{}", line);
    {
        std::vector<std::pair<u64, u32>> pcs;
        for (const auto& [pc, e] : fallback_pcs)
            pcs.emplace_back(e.first, pc);
        std::sort(pcs.rbegin(), pcs.rend());
        std::string top;
        for (std::size_t i = 0; i < pcs.size() && i < 8; i++)
            top += fmt::format(" {:08x}={:08x}:{}", pcs[i].second, fallback_pcs[pcs[i].second].second,
                               pcs[i].first);
        LOG_INFO(Core_ARM11,
                 "JITCOUNT dyncom blocks: no-jit={} thumb={} no-region={} region-too-long={}; top PCs:{}",
                 fallback_why[0], fallback_why[1], fallback_why[2], fallback_why[3], top);
    }
    {
        static const char* fl = "NZCV";
        std::string fline;
        for (int f = 0; f < 4; f++)
            fline += fmt::format(" {}: set {:.2f}/ARM, dead {:.0f}% in-region / {:.0f}% with successors", fl[f],
                                 double(flag_set_total[f]) / t.arm,
                                 100.0 * flag_dead_in_total[f] / std::max<u64>(flag_set_total[f], 1),
                                 100.0 * flag_dead_out_total[f] / std::max<u64>(flag_set_total[f], 1));
        LOG_INFO(Core_ARM11, "JITCOUNT flags (C7b potential):{}", fline);
    }
    if (vfp_total[0]) {
        std::string kinds;
        for (int k = 0; k < VkKinds; k++)
            kinds += fmt::format(" {}:{:.1f}%", VfpKindNames[k], 100.0 * vfp_kind_total[k] / t.arm);
        const double runs = std::max<double>(1.0, vfp_runs_total[0] + vfp_runs_total[1] + vfp_runs_total[2] + vfp_runs_total[3]);
        LOG_INFO(Core_ARM11,
                 "JITCOUNT VFP (G3): data ops {:.1f}% of ARM; S reads {:.2f}/data op, {:.0f}% already in the "
                 "region; S writes {:.0f}% overwritten unread; data ops per VFP run 1:{:.0f}% 2-3:{:.0f}% "
                 "4-7:{:.0f}% 8+:{:.0f}% (of runs); kinds (% of ARM):{}",
                 100.0 * vfp_total[0] / t.arm, double(vfp_total[1]) / vfp_total[0],
                 100.0 * vfp_total[2] / std::max<u64>(vfp_total[1], 1),
                 100.0 * vfp_total[4] / std::max<u64>(vfp_total[3], 1), 100.0 * vfp_runs_total[0] / runs,
                 100.0 * vfp_runs_total[1] / runs, 100.0 * vfp_runs_total[2] / runs,
                 100.0 * vfp_runs_total[3] / runs, kinds);
    }
    std::vector<std::pair<u64, u32>> ops;
    for (u32 k = 0; k < 64 + 1024; k++)
        if (t.op[k])
            ops.emplace_back(t.op[k], k);
    std::sort(ops.rbegin(), ops.rend());
    line.clear();
    for (std::size_t i = 0; i < ops.size() && i < 20; i++) {
        const char* name = CountOpName(ops[i].second);
        line += name ? fmt::format(" {}:{:.1f}", name, 100.0 * ops[i].first / t.ppc)
                     : fmt::format(" op{}:{:.1f}", ops[i].second, 100.0 * ops[i].first / t.ppc);
    }
    LOG_INFO(Core_ARM11, "JITCOUNT executed PPC 'other' by opcode (% of PPC executed):{}", line);
    // loops: self-linking regions, and pairs that link to each other
    std::unordered_map<u32, const Folded*> by_pc;
    for (const auto& f : t.folded)
        if (!by_pc.count(f.pc) || by_pc[f.pc]->entries < f.entries)
            by_pc[f.pc] = &f;
    u64 self_ppc = 0, pair_ppc = 0;
    for (const auto& f : t.folded) {
        const u64 ppc = f.entries * f.words;
        if (f.loop) {
            self_ppc += ppc;
            continue;
        }
        for (u32 tgt : {f.target0, f.target1}) {
            auto it = by_pc.find(tgt);
            if (tgt && it != by_pc.end() &&
                (it->second->target0 == f.pc || it->second->target1 == f.pc)) {
                pair_ppc += ppc;
                break;
            }
        }
    }
    LOG_INFO(Core_ARM11,
             "JITCOUNT loops: self-loop regions {:.1f}% of PPC executed, 2-region loops {:.1f}%",
             100.0 * self_ppc / t.ppc, 100.0 * pair_ppc / t.ppc);
    {
        std::string eline;
        for (int k = 0; k < EndKinds; k++)
            if (t.ends[k])
                eline += fmt::format(" {}={:.1f}%/{:.1f}", EndNames[k], 100.0 * t.ends[k] / t.entries,
                                     double(t.end_arm[k]) / t.ends[k]);
        LOG_INFO(Core_ARM11, "JITCOUNT region ends (% of region runs / ARM per run):{}", eline);
    }
    std::vector<const Folded*> top;
    for (const auto& f : t.folded)
        top.push_back(&f);
    std::sort(top.begin(), top.end(), [](const Folded* a, const Folded* b) {
        return a->entries * a->words > b->entries * b->words;
    });
    for (std::size_t i = 0; i < top.size() && i < 30; i += 5) {
        line.clear();
        for (std::size_t j = i; j < top.size() && j < i + 5; j++) {
            const Folded& f = *top[j];
            line += fmt::format(" {:08x}:n{}/w{}/x{}/{:.1f}%{}", f.pc, f.n, f.words, f.entries,
                                100.0 * f.entries * f.words / t.ppc, f.loop ? "/L" : "");
        }
        LOG_INFO(Core_ARM11, "JITCOUNT top regions (pc:ARM/PPC words/runs/share, L=self-loop):{}", line);
    }
}
} // namespace

void CountFallback(u32 pc, u32 why, u32 inst) {
    fallback_why[why & 3]++;
    if (fallback_pcs.size() < 65536 || fallback_pcs.count(pc)) {
        auto& e = fallback_pcs[pc];
        e.first++;
        e.second = inst;
    }
}

void Jit::CountFold(bool keep) {
    if (!counts)
        return;
    auto& t = count_totals;
    for (std::size_t i = 0; i < counts->regions.size(); i++) {
        const CountRegion& r = counts->regions[i];
        const u64 c = counts->table[i];
        if (!c)
            continue;
        const u32 words = static_cast<u32>(r.end - r.body) - r.slow_words;
        t.entries += c;
        t.arm += c * r.n;
        t.ppc += c * words;
        for (int k = 0; k < ClsCount; k++) {
            t.cls_arm[k] += c * r.cls_n[k];
            t.cls_ppc[k] += c * r.cls_w[k];
        }
        { // density: lines with at least one non-slow word (the body as laid out) vs packed
            u32 lines = 0;
            std::uintptr_t last = ~std::uintptr_t{0};
            std::size_t sj = 0;
            for (const u32* w = r.body; w < r.end; w++) {
                while (sj < r.slow.size() && w >= r.slow[sj].second)
                    sj++;
                if (sj < r.slow.size() && w >= r.slow[sj].first)
                    continue;
                const std::uintptr_t line = reinterpret_cast<std::uintptr_t>(w) >> 5;
                if (line != last)
                    lines++, last = line;
            }
            t.lines_hot += c * lines;
            t.lines_packed += c * ((words + 7) / 8);
        }
        for (const auto& [id, target] : r.exits)
            if (const u32 n = counts->exit_table[id])
                t.edges[(u64{r.pc} << 32) | target] += n;
        t.spill += c * r.n_spill, t.evict += c * r.n_evict, t.first_load += c * r.n_first_load;
        t.cond_cached += c * r.n_cond_cached, t.cond_uncached += c * r.n_cond_uncached;
        t.cond_branch += c * r.n_cond_branch, t.carry_in += c * r.n_carry_in;
        if (r.n_wb_calls) // one write-back path runs per region run: the average over its exits
            t.wb_store += double(c) * r.n_wb_store / r.n_wb_calls;
        { // Bet A item 1: categories of the executed (non-slow) words (+ item 16: state lines)
            u64 line_bits[8] = {}; // ARMul_State offsets / 32 (first 16 KB)
            std::size_t sk = 0, mk = 0;
            u8 cat = 0;
            for (const u32* w = r.body; w < r.end; w++) {
                while (mk < r.cat_marks.size() && r.cat_marks[mk].first <= w)
                    cat = r.cat_marks[mk++].second;
                while (sk < r.slow.size() && w >= r.slow[sk].second)
                    sk++;
                if (sk < r.slow.size() && w >= r.slow[sk].first)
                    continue;
                const u32 op = w[0] >> 26, ra = (w[0] >> 16) & 31;
                const bool state = ra == 31 && (op == 32 || op == 36 || op == 48 || op == 52 || op == 50 || op == 54);
                t.cat_words[cat < 6 ? cat : 0][state ? 1 : 0] += c;
                {
                    const u32 op0 = w[0] >> 26;
                    t.cat_op[cat < 6 ? cat : 0][op0 == 31 ? 64 + ((w[0] >> 1) & 1023) : op0] += c;
                }
                if (state) {
                    const u32 off = w[0] & 0xFFFF;
                    if (off < 16384)
                        line_bits[(off >> 5) / 64] |= u64{1} << ((off >> 5) % 64);
                }
            }
            u32 lines = 0;
            for (const u64 b : line_bits)
                lines += static_cast<u32>(__builtin_popcountll(b));
            t.state_lines += c * lines;
        }
        std::size_t si = 0;
        for (const u32* w = r.body; w < r.end; w++) {
            while (si < r.slow.size() && w >= r.slow[si].second)
                si++;
            if (si < r.slow.size() && w >= r.slow[si].first)
                continue; // inline slow path
            const int kind = CountKindOf(w[0], w > r.body ? w[-1] : 0);
            t.kind[kind] += c;
            if (kind == KOther) {
                const u32 op = w[0] >> 26;
                t.op[op == 31 ? 64 + ((w[0] >> 1) & 1023) : op] += c;
            }
        }
        for (int f = 0; f < 4; f++) {
            flag_set_total[f] += c * r.flag_set[f];
            flag_dead_in_total[f] += c * r.flag_dead_in[f];
            flag_dead_out_total[f] += c * r.flag_dead_out[f];
        }
        vfp_total[0] += c * r.vfp_ops;
        vfp_total[1] += c * r.vfp_reads;
        vfp_total[2] += c * r.vfp_reads_known;
        vfp_total[3] += c * r.vfp_writes;
        vfp_total[4] += c * r.vfp_writes_dead;
        for (int k = 0; k < 4; k++)
            vfp_runs_total[k] += c * r.vfp_runs[k];
        for (int k = 0; k < VkKinds; k++)
            vfp_kind_total[k] += c * r.vfp_kind[k];
        t.ends[r.end_kind] += c;
        t.end_arm[r.end_kind] += c * r.n;
        t.folded.push_back({r.pc, r.n, words, r.loop, r.target[0], r.target[1], c,
                            static_cast<u32>((r.end - r.body) * 4)});
    }
    if (keep) { // window report: keep the regions, restart their counts
        std::fill(counts->table.get(), counts->table.get() + counts->regions.size(), 0u);
        std::fill(counts->exit_table.get(), counts->exit_table.get() + counts->exit_next, 0u);
        return;
    }
    counts->regions.clear();
    counts->exit_next = 0; // the code holding the exit counters is being dropped
    std::fill(counts->table.get(), counts->table.get() + CountState::Max, 0u);
}

namespace {
// The JITs the sampler asks (one per emulated core; set and cleared on the emulation thread,
// which the sampler interrupts on its own core)
Jit* volatile mapped_jits[4] = {};
Jit* volatile count_jits[4] = {}; // JITs with jitcount state (CountReportWindow)
bool ClassifyAny(u32 pc, int& kind, int& cls, u32& guest) {
    for (Jit* j : mapped_jits)
        if (j && j->Classify(pc, kind, cls, guest))
            return true;
    return false;
}
} // namespace

namespace {
void Trace(const char* fmt_str, ...) __attribute__((format(printf, 1, 2)));
void Trace(const char* fmt_str, ...) {
    if (!(g_diag & DiagTrace) || !g_trace)
        return;
    char line[160];
    va_list args;
    va_start(args, fmt_str);
    const int n = std::vsnprintf(line, sizeof(line), fmt_str, args);
    va_end(args);
    if (n > 0)
        g_trace(line, n < static_cast<int>(sizeof(line)) ? n : static_cast<int>(sizeof(line)) - 1);
}
} // namespace

void TraceRun(u32 pc, const void* code, int ran) {
    static u32 runs = 0;
    if (ran < 0)
        runs++;
    if (runs > 64 && (runs & 0xfff) != 0)
        return;
    if (ran < 0)
        Trace("[citra jit] run #%u pc=%08x code=%p", static_cast<unsigned>(runs),
              static_cast<unsigned>(pc), code);
    else
        Trace("[citra jit] ret #%u ran=%d", static_cast<unsigned>(runs), ran);
}

namespace {

// Code memory per emulated core: half the area each (two cores on the old 3DS; 16 MB on the
// console, 8 MB in Cemu). A full slice flushes that core only. At a fixed 4 MB, nearly all flushes
// were full slices (85 in a 3-run battery).
constexpr std::size_t SliceCores = 2;
// Words one instruction may need at most (LDM/STM of 16 registers with slow paths)
constexpr std::size_t InstrReserveWords = 900;

// Registers in generated code: r31 = ARMul_State*, r30 = page pointer array, r29 = LDM/STM
// address, r28 = STM's old base, r27 = instruction budget left, r26 = budget at entry;
// r0 and r3-r12 are scratch (clobbered by helper calls)
constexpr u32 CPU = R31;
constexpr u32 PAGES = R30;
constexpr u32 MADDR = R29;
constexpr u32 OLDBASE = R28;
constexpr u32 BUDGET = R27;
constexpr u32 BUDGET0 = R26;
constexpr u32 FMBASE = R25; // jitfmreg: the fastmem base (the guest-register pool is then r14-r24)
constexpr s32 FrameSize = 352; // back chain, LR word, r14-r31 at 8..79, scratch 80..95 (jitvfast),
                                // tier-2 value slots 96..351

struct Offsets {
    s32 reg[16];
    s32 n, z, c, v, t;
    s32 extreg; // VFP registers (ExtReg[0])
    s32 fpscr;
};

Offsets MakeOffsets(const ARMul_State& cpu) {
    const auto at = [&cpu](const void* field) {
        return static_cast<s32>(static_cast<const char*>(field) -
                                reinterpret_cast<const char*>(&cpu));
    };
    Offsets o{};
    for (int i = 0; i < 16; i++)
        o.reg[i] = at(&cpu.Reg[i]);
    o.n = at(&cpu.NFlag);
    o.z = at(&cpu.ZFlag);
    o.c = at(&cpu.CFlag);
    o.v = at(&cpu.VFlag);
    o.t = at(&cpu.TFlag);
    o.extreg = at(&cpu.ExtReg[0]);
    o.fpscr = at(&cpu.VFP[VFP_FPSCR]);
    return o;
}

// Slow paths: the same accessors dyncom uses
// C1 ledger: time base ticks and calls of the slow paths
// kind: 0 Unmapped, 1 Memory, 2 RasterizerCachedMemory, 3 watchpoint, 4 misaligned, 5 other
// (the page type of the access; a top-pages table finds where they go)
} // namespace
std::unordered_map<u32, u32> g_slow_pages; // page -> calls (C1, reset with the ledger)
std::unordered_map<u32, u32> g_slow_callers; // guest pc -> heap slow calls (needs jitmap=1)
namespace {
struct SlowTimer {
    const u32 t0 = Tick();
    u32 kind = 5;
    u32 region = 3, write = 0;
    bool detail = false;
    SlowTimer(ARMul_State* cpu, u32 addr, u32 width, u32 is_write, const void* from = nullptr) {
        if (!g_ledger_detail)
            return;
        detail = true;
        write = is_write;
        region = (addr >= 0x1FF00000 && addr < 0x1FF80000) ? 0
                 : (addr >= 0x1F000000 && addr < 0x1F600000) ? 1
                 : (addr >= 0x14000000 && addr < 0x1C000000) ? 2 : 3;
        const auto pt = cpu->memory.GetCurrentPageTable();
        if (width > 1 && (addr & (width - 1)))
            kind = 4;
        else if (pt)
            kind = std::min<u32>(static_cast<u32>(pt->attributes[addr >> Memory::CITRA_PAGE_BITS]), 3);
        if (region == 2 && pt && pt->GetPointerArray()[addr >> Memory::CITRA_PAGE_BITS] != nullptr)
            region = 4;
        if ((region == 2 || region == 4) && from) {
            int k, cls;
            u32 guest = 0;
            if (ClassifyAny(static_cast<u32>(reinterpret_cast<std::uintptr_t>(from)), k, cls, guest) &&
                (g_slow_callers.size() < 4096 || g_slow_callers.count(guest)))
                g_slow_callers[guest]++;
        }
        if (g_slow_pages.size() < 4096 || g_slow_pages.count(addr >> 12))
            g_slow_pages[addr >> 12]++;
    }
    ~SlowTimer() {
        const u32 dt = Tick() - t0;
        g_stats.slow_calls++;
        g_stats.slow_ticks += dt;
        g_stats.slow_kind_calls[kind]++;
        g_stats.slow_kind_ticks[kind] += dt;
        if (detail) {
            g_stats.slow_region_calls[region][write]++;
            g_stats.slow_region_ticks[region][write] += dt;
        }
    }
};
u32 Read32(ARMul_State* cpu, u32 addr) {
    SlowTimer t(cpu, addr, 4, 0, __builtin_return_address(0));
    return cpu->ReadMemory32(addr);
}
u32 Read16(ARMul_State* cpu, u32 addr) {
    SlowTimer t(cpu, addr, 2, 0, __builtin_return_address(0));
    return cpu->ReadMemory16(addr);
}
u32 Read8(ARMul_State* cpu, u32 addr) {
    SlowTimer t(cpu, addr, 1, 0, __builtin_return_address(0));
    return cpu->ReadMemory8(addr);
}
void Write32(ARMul_State* cpu, u32 addr, u32 value) {
    SlowTimer t(cpu, addr, 4, 1, __builtin_return_address(0));
    cpu->WriteMemory32(addr, value);
}
void Write16(ARMul_State* cpu, u32 addr, u32 value) {
    SlowTimer t(cpu, addr, 2, 1, __builtin_return_address(0));
    cpu->WriteMemory16(addr, static_cast<u16>(value));
}
void Write8(ARMul_State* cpu, u32 addr, u32 value) {
    SlowTimer t(cpu, addr, 1, 1, __builtin_return_address(0));
    cpu->WriteMemory8(addr, static_cast<u8>(value));
}

constexpr u32 Bit(u32 v, int b) {
    return (v >> b) & 1;
}
constexpr u32 Bits(u32 v, int lo, int hi) {
    return (v >> lo) & ((1u << (hi - lo + 1)) - 1);
}

enum class Result { Unsupported, Next, Ended };

class Tier2;

class Compiler {
    friend class Tier2; // tier2.inc: the IR backend reuses the cache, exits and memory paths

public:
    Compiler(Emitter& e, const Offsets& o) : e(e), o(o) {
        fixed = g_tier2 ? 0 : g_fixed & ((1u << GuestCount) - 1);
        kfixed = static_cast<u32>(__builtin_popcount(fixed));
        Forget();
    }

    // u32 region(ARMul_State* cpu, u32 budget): returns the instructions it ran (regions it
    // links to included). Linked regions enter at their body, after this.
    // C2b (battery key jitcold): memory slow paths out of line, after the epilogue, so the fast
    // path falls through. bc reaches +-32 KB: Compile ends a region at ColdRegionWords and
    // at most ColdMax stubs are deferred (the rest stay inline).
    static constexpr u32 ColdRegionWords = 3500, ColdMax = 64;
    struct Cold {
        std::array<u32*, 6> from{};
        u32* back;
        u32 pc, width;
        bool write;
        u32 reg; // value register: the loaded value's destination, or the stored value's source
        u32* site = nullptr; // fastmem: the window access this stub redoes after a fault
        u32 vfp_inst = 0;    // jitvcold: a VFP fallback (dyncom's routine for this instruction)
    };
    std::vector<Cold> cold;
    const u32* region_start = nullptr;
    // I1 (jitcount): inline slow paths the fast path jumps over (not executed normally)
    std::vector<std::pair<const u32*, const u32*>> slow_ranges;
    u32 slow_words = 0;
    bool in_slow = false;
    // Bet A item 1 (jitcount): what each emitted word is for. Words carry the category set when
    // they were emitted; guest-state loads/stores inside each category are split out by opcode.
    enum WordCat : u8 { CatWork, CatFlags, CatExit, CatAddr, CatHandback, CatCond, WordCats };
    std::vector<std::pair<const u32*, u8>> cat_marks;
    u8 cat_now = CatWork;
    struct CountState* count_state = nullptr;   // Bet A item 6 (jitcount): exit counters
    std::vector<std::pair<u32, u32>> exit_ids;  // (counter id, target pc)
    // Bet A items 3/5/8/9 (jitcount, compile-time counts per region; executed = x region runs):
    // dirty evictions (spill stores) and evictions, first-use loads of guest state, write-back
    // stores and the exits that emit them, carry consumers, conditional instructions cached /
    // uncached (Flush + run on memory state), conditional branches on cached flags
    u16 n_spill = 0, n_evict = 0, n_first_load = 0, n_wb_store = 0, n_wb_calls = 0, n_carry_in = 0,
        n_cond_cached = 0, n_cond_uncached = 0, n_cond_branch = 0;
    void SetCat(u8 k) {
        if ((!g_count && !g_cat_map) || recording || k == cat_now)
            return;
        cat_marks.emplace_back(e.Ptr(), k);
        cat_now = k;
    }
    struct CatScope {
        Compiler& c;
        u8 prev;
        CatScope(Compiler& c_, u8 k) : c(c_), prev(c_.cat_now) {
            c.SetCat(k);
        }
        ~CatScope() {
            c.SetCat(prev);
        }
    };
    void SlowFrom(const u32* from) {
        if (recording || in_slow || from == e.Ptr())
            return;
        slow_ranges.emplace_back(from, e.Ptr());
        slow_words += static_cast<u32>(e.Ptr() - from);
    }
    bool Deferrable() const {
        return g_cold && !recording && region_start && cold.size() < ColdMax &&
               e.Ptr() - region_start < static_cast<std::ptrdiff_t>(ColdRegionWords + InstrReserveWords);
    }
    /// The VFP fallback (dyncom's routine for inst) for these branches; jitvcold: out of line, so
    /// the fast paths of consecutive VFP instructions stay contiguous in the cache
    void VfpFallback(std::initializer_list<u32*> from, u32 inst) {
        if (g_vfp_cold && Deferrable()) {
            Cold c{};
            std::size_t k = 0;
            for (u32* b : from)
                if (b && k < c.from.size())
                    c.from[k++] = b;
            if (k == from.size() - std::count(from.begin(), from.end(), nullptr)) {
                c.back = e.Ptr();
                c.vfp_inst = inst;
                cold.push_back(c);
                return;
            }
        }
        u32* done = e.B();
        for (u32* b : from)
            if (b)
                e.Bind(b);
        e.MR(R3, CPU);
        e.LoadImm(R4, inst);
        e.CallAbs(reinterpret_cast<const void*>(&JitVfpCdp));
        e.Bind(done);
    }
    void EmitCold() {
        for (const Cold& c : cold) {
            for (u32* b : c.from)
                if (b)
                    e.Bind(b);
            if (c.vfp_inst) {
                e.MR(R3, CPU);
                e.LoadImm(R4, c.vfp_inst);
                e.CallAbs(reinterpret_cast<const void*>(&JitVfpCdp));
                Emitter::Bind(e.B(), c.back);
                continue;
            }
            if (c.site && g_fm_check) {
                // jitfmchk: faults and hot-site patches enter a page-table access first; only a
                // page without a host pointer (guarded, rasterizer-cached, DSP RAM, unmapped) or a
                // misaligned access goes on to the C++ slow path below
                SiteAdd(c.site, e.Ptr(), c.pc);
                u32 *to_slow1, *to_slow2;
                CheckedAccess(c.width, c.write, c.reg, to_slow1, to_slow2);
                Emitter::Bind(e.B(), c.back);
                e.Bind(to_slow1);
                if (to_slow2)
                    e.Bind(to_slow2);
            } else if (c.site) {
                SiteAdd(c.site, e.Ptr(), c.pc);
            }
            SetPC(c.pc);
            e.MR(R3, CPU);
            e.MR(R4, R5);
            if (c.write) {
                e.MR(R5, c.reg);
                e.CallAbs(c.width == 4   ? reinterpret_cast<const void*>(&Write32)
                          : c.width == 2 ? reinterpret_cast<const void*>(&Write16)
                                         : reinterpret_cast<const void*>(&Write8));
            } else {
                e.CallAbs(c.width == 4   ? reinterpret_cast<const void*>(&Read32)
                          : c.width == 2 ? reinterpret_cast<const void*>(&Read16)
                                         : reinterpret_cast<const void*>(&Read8));
                e.MR(c.reg, R3);
            }
            Emitter::Bind(e.B(), c.back);
        }
        cold.clear();
    }

    void Prologue(u32 pages) {
        region_start = e.Ptr();
        e.STWU(R1, R1, -FrameSize);
        e.MFLR(R0);
        e.STW(R0, R1, FrameSize + 4);
        for (u32 r = R14; r <= R31; r++)
            e.STW(r, R1, 8 + 4 * static_cast<s32>(r - R14));
        e.MR(CPU, R3);
        e.MR(BUDGET0, R4);
        e.MR(BUDGET, R4);
        e.LoadImm(PAGES, pages);
        if (fm_reg)
            e.LoadImm(FMBASE, Fastmem::g_base); // jitfmreg: kept for every linked region
        LoadFixed(); // C5: entered from C++
    }

    void Epilogue() {
        for (u32* b : to_epilogue)
            e.Bind(b);
        if (g_bench_stamp)
            BenchStamp(e, 1);
        StoreFixed(); // C5: back to C++
        e.SUBF(R3, BUDGET, BUDGET0);
        e.LWZ(R0, R1, FrameSize + 4);
        for (u32 r = R14; r <= R31; r++)
            e.LWZ(r, R1, 8 + 4 * static_cast<s32>(r - R14));
        e.MTLR(R0);
        e.ADDI(R1, R1, FrameSize);
        e.BLR();
    }

    /// Leaves for a known ARM target: a 3-word stub that Jit::Link later turns into a budget
    /// check and a jump into the target region, then (until then, or when the budget is short)
    /// PC = target and return.
    void ExitTo(u32 target) {
        CatScope cat(*this, CatExit);
        WriteBack();
        if (count_state && !recording && count_state->exit_next < CountState::ExitMax) {
            const u32 id = count_state->exit_next++;
            count_state->exit_table[id] = 0;
            exit_ids.emplace_back(id, target);
            e.LoadImm(R11, static_cast<u32>(reinterpret_cast<std::uintptr_t>(&count_state->exit_table[id])));
            e.LWZ(R12, R11, 0);
            e.ADDI(R12, R12, 1);
            e.STW(R12, R11, 0);
        }
        if (!caching)
            LoadFixed(); // C5: uncached code changed them in memory; the next region expects them
        u32* stub = e.Ptr();
        e.Emit(0x48000000 | 12); // b exit (3 words on)
        e.Emit(0x60000000);      // nop
        e.Emit(0x60000000);
        SetPC(target);
        to_epilogue.push_back(e.B());
        links.emplace_back(stub, target);
    }
    /// Leaves after an indirect branch (PC already set)
    void ExitIndirect() {
        CatScope cat(*this, CatExit);
        WriteBack();
        if (!caching)
            LoadFixed();
        if (dispatcher) {
            Emitter::Bind(e.B(), dispatcher);
            return;
        }
        to_epilogue.push_back(e.B());
    }
    u32* dispatcher = nullptr;

    // --- guest state cache: ARM r0-r14 and N/Z/C/V live in r14-r25 within a region. Loaded on
    // first use, written back on every exit path and before dyncom runs an instruction.
    // Conditional instructions run uncached (flushed first), so both paths agree at the join.
    static constexpr u32 F_N = 16, F_Z = 17, F_C = 18, F_V = 19, GuestCount = 20, PoolMax = 12;
    // jitfmreg: the fastmem base lives in r25 (the last pool register), so the pool is 11
    u32 pool = PoolMax;
    bool fm_reg = false;
    s8 host[GuestCount];
    bool dirty[GuestCount];
    s8 owner[PoolMax];
    u32 victim = 0;
    bool caching = true;
    // Dry run of a conditional instruction: records the guest state it touches, emits nothing
    bool recording = false;
    u32 used = 0;
    u32 pinned = 0;

    // Compile-time cache state, for code with two paths that make the same cache operations in
    // the same order (both end in the same state)
    struct CacheState {
        s8 host[GuestCount];
        bool dirty[GuestCount];
        s8 owner[PoolMax];
        u32 victim;
        bool operator==(const CacheState& b) const {
            return std::equal(std::begin(host), std::end(host), std::begin(b.host)) &&
                   std::equal(std::begin(dirty), std::end(dirty), std::begin(b.dirty)) &&
                   std::equal(std::begin(owner), std::end(owner), std::begin(b.owner)) &&
                   victim == b.victim;
        }
    };
    CacheState SaveCache() const {
        CacheState c;
        std::copy(std::begin(host), std::end(host), std::begin(c.host));
        std::copy(std::begin(dirty), std::end(dirty), std::begin(c.dirty));
        std::copy(std::begin(owner), std::end(owner), std::begin(c.owner));
        c.victim = victim;
        return c;
    }
    void RestoreCache(const CacheState& c) {
        std::copy(std::begin(c.host), std::end(c.host), std::begin(host));
        std::copy(std::begin(c.dirty), std::end(c.dirty), std::begin(dirty));
        std::copy(std::begin(c.owner), std::end(c.owner), std::begin(owner));
        victim = c.victim;
    }

    // C5 (battery key c5=<mask of guest ids>): these guest registers/flags keep one slot each
    // (slots 0..kfixed-1, in id order) across linked regions and the dispatcher. Loaded by the
    // prologue, stored by the epilogue (back to C++); around code that uses the CPU state in
    // memory (uncached instructions, dyncom hand-backs) stored first and reloaded after.
    u32 fixed = 0, kfixed = 0;
    bool IsFixed(u32 g) const {
        return (fixed >> g) & 1;
    }
    void Forget() {
        fm_reg = g_fm_reg == 1 && !g_tier2 && Fastmem::g_base != 0;
        pool = fm_reg || (g_fm_reg == 2 && !g_tier2) ? PoolMax - 1 : PoolMax;
        victim %= pool;
        std::fill(std::begin(host), std::end(host), -1);
        std::fill(std::begin(dirty), std::end(dirty), false);
        std::fill(std::begin(owner), std::end(owner), -1);
        s8 slot = 0;
        for (u32 g = 0; g < GuestCount; g++) {
            if (!IsFixed(g))
                continue;
            owner[slot] = static_cast<s8>(g);
            host[g] = slot++;
            dirty[g] = true; // a linked region may have changed it: stored on every way out
        }
    }
    void LoadFixed() {
        for (u32 g = 0; g < GuestCount; g++)
            if (IsFixed(g))
                e.LWZ(R14 + host[g], CPU, Off(g));
    }
    void StoreFixed() {
        for (u32 g = 0; g < GuestCount; g++)
            if (IsFixed(g))
                e.STW(R14 + host[g], CPU, Off(g));
    }
    s32 Off(u32 g) const {
        return g < 16 ? o.reg[g] : g == F_N ? o.n : g == F_Z ? o.z : g == F_C ? o.c : o.v;
    }
    /// jithoist: load these guest registers (in order) into the cache now, at most what leaves the
    /// pool room conditional instructions need
    void Preload(const u8* regs, u32 count) {
        const u32 room = pool - kfixed > 3 ? pool - kfixed - 3 : 0;
        u32 done = 0;
        for (u32 i = 0; i < count && done < room; i++) {
            if (IsFixed(regs[i]) || host[regs[i]] >= 0)
                continue;
            HostReg(regs[i], true);
            done++;
        }
    }
    u32 HostReg(u32 g, bool load) {
        if (recording) {
            used |= 1u << g;
            return R14;
        }
        if (host[g] >= 0)
            return R14 + host[g];
        s32 slot = -1;
        for (u32 i = 0; i < pool && slot < 0; i++)
            if (owner[i] < 0)
                slot = static_cast<s32>(i);
        while (slot < 0) {
            if (victim >= kfixed && !(pinned & (1u << owner[victim])))
                slot = static_cast<s32>(victim);
            victim = (victim + 1) % pool;
        }
        if (owner[slot] >= 0) {
            const u32 old = static_cast<u32>(owner[slot]);
            n_evict++;
            if (dirty[old]) {
                e.STW(R14 + slot, CPU, Off(old));
                n_spill++;
            }
            host[old] = -1;
            dirty[old] = false;
        }
        owner[slot] = static_cast<s8>(g);
        host[g] = static_cast<s8>(slot);
        dirty[g] = false;
        if (load) {
            e.LWZ(R14 + slot, CPU, Off(g));
            n_first_load++;
        }
        return R14 + slot;
    }
    void Load(u32 g, u32 dst) {
        if (!caching) {
            e.LWZ(dst, CPU, Off(g));
            return;
        }
        const u32 h = HostReg(g, true);
        if (h != dst)
            e.MR(dst, h);
    }
    void Store(u32 src, u32 g) {
        if (!caching) {
            e.STW(src, CPU, Off(g));
            return;
        }
        const u32 h = HostReg(g, false);
        if (recording)
            return;
        if (h != src)
            e.MR(h, src);
        dirty[g] = true;
    }
    /// Emits the stores of dirty cached state (the compile-time state is left as it is); the C5
    /// fixed registers stay in their slots (all = true: stored too, for code that reads memory)
    void WriteBack(bool all = false) {
        if (!recording)
            n_wb_calls++;
        for (u32 g = 0; g < GuestCount; g++)
            if (host[g] >= 0 && dirty[g] && (all || !IsFixed(g))) {
                e.STW(R14 + host[g], CPU, Off(g));
                if (!recording)
                    n_wb_store++;
            }
    }
    void Flush() {
        WriteBack(true);
        Forget();
    }

    std::vector<std::pair<u32*, u32>> links;

    std::vector<u32*> to_epilogue;

    void SetPC(u32 value) {
        e.LoadImm(R4, value);
        e.STW(R4, CPU, o.reg[15]);
    }

    /// Classes that run through dyncom's own handler (JitRunOne) inside a region: they never
    /// branch, and the handler checks the condition itself
    static bool ViaDyncom(u32 inst) {
        const u32 cond = inst >> 28;
        const u32 rd = Bits(inst, 12, 15), rn = Bits(inst, 16, 19);
        if (cond == 0xf)
            return inst == 0xf57ff01f; // CLREX
        const u32 cp = Bits(inst, 8, 11);
        const bool vfp = cp == 10 || cp == 11;
        if (Bits(inst, 24, 27) == 0xe) { // VFP CDP/VMOV/VMRS/VMSR, MRC p15, MCR p15 barriers
            if (vfp || (cp == 15 && Bit(inst, 4) && Bit(inst, 20)))
                return true;
            return cp == 15 && Bit(inst, 4) && Bits(inst, 16, 19) == 7 && Bits(inst, 0, 3) == 10;
        }
        if (Bits(inst, 25, 27) == 6) // VLDR/VSTR/VLDM/VSTM/VPUSH/VPOP (and VMOV pairs)
            return vfp;
        if ((inst & 0x0f8000f0) == 0x01800090) // LDREX*/STREX* (LDREX's Rm field is 1111)
            return rd != 15 && rn != 15 && (Bit(inst, 20) || Bits(inst, 0, 3) != 15);
        if ((inst & 0x0f0000f0) == 0x00000090) // MUL/MLA/UMULL/SMULL/...
            return rd != 15 && rn != 15;
        if ((inst & 0x0f900090) == 0x01000080) // SMLAxy/SMULxy/...
            return rd != 15 && rn != 15;
        if ((inst & 0x0f9000f0) == 0x01000050) // QADD/QSUB/...
            return rd != 15;
        if ((inst & 0x0fbf0fff) == 0x010f0000) // MRS
            return rd != 15;
        if (Bits(inst, 25, 27) == 0 && Bit(inst, 4) && !Bit(inst, 7)) { // register-shift DP
            const u32 opcode = Bits(inst, 21, 24);
            if (opcode >= 8 && opcode <= 11 && !Bit(inst, 20))
                return false;
            return rd != 15;
        }
        if (Bits(inst, 25, 27) == 0 && Bit(inst, 7) && Bit(inst, 4) && !Bit(inst, 20) &&
            Bits(inst, 5, 6) >= 2) // LDRD/STRD
            return rd < 14 && !(rn == 15 && (!Bit(inst, 24) || Bit(inst, 21)));
        if (Bits(inst, 25, 27) == 3 && Bit(inst, 4)) // media
            return rd != 15 && Bits(inst, 20, 24) != 0x1f; // (not UDF)
        return false;
    }

    /// OneClass of an instruction ViaDyncom accepted (same tests, same order)
    static u32 OneClassOf(u32 inst) {
        const u32 cp = Bits(inst, 8, 11);
        const bool vfp = cp == 10 || cp == 11;
        if ((inst >> 28) == 0xf)
            return OneClrex;
        if (Bits(inst, 24, 27) == 0xe)
            return !vfp ? OneCp15 : Bit(inst, 4) ? OneVfpMove : OneVfpData;
        if (Bits(inst, 25, 27) == 6)
            return OneVfpLdSt;
        if ((inst & 0x0f8000f0) == 0x01800090)
            return OneExclusive;
        if ((inst & 0x0f0000f0) == 0x00000090)
            return OneMultiply;
        if ((inst & 0x0f900090) == 0x01000080)
            return OneDspMul;
        if ((inst & 0x0f9000f0) == 0x01000050)
            return OneSat;
        if ((inst & 0x0fbf0fff) == 0x010f0000)
            return OneMrs;
        if (Bits(inst, 25, 27) == 0 && Bit(inst, 4) && !Bit(inst, 7))
            return OneRegShift;
        if (Bits(inst, 25, 27) == 0 && Bit(inst, 7) && Bit(inst, 4))
            return OneDual;
        if (Bits(inst, 25, 27) == 3 && Bit(inst, 4))
            return OneMedia;
        return OneOther;
    }

    void RunViaDyncom(u32 pc, u32 offset, u32 inst) {
        CatScope cat(*this, CatHandback);
        Flush();
        SetPC(pc);
        e.MR(R3, CPU);
        e.LoadImm(R4, offset);
        e.LI(R5, static_cast<s16>(OneClassOf(inst)));
        e.CallAbs(reinterpret_cast<const void*>(&JitRunOne));
        LoadFixed(); // C5: dyncom ran on the CPU state in memory
    }

    /// Emits one ARM instruction at pc, or nothing when it isn't supported.
    Result Instr(u32 inst, u32 pc) {
        const u32 cond = inst >> 28;
        const bool ends = (inst & 0x0e000000) == 0x0a000000 ||
                          (inst & 0x0ffffff0) == 0x012fff10 || (inst & 0x0ffffff0) == 0x012fff30 ||
                          (Bits(inst, 26, 27) == 1 && Bit(inst, 20) && Bits(inst, 12, 15) == 15) ||
                          Bits(inst, 25, 27) == 4 || IsMovePC(inst);
        if (cond != 0xe && cond != 0xf && !ends && Supported(inst))
            return CachedConditional(inst, pc, cond);
        if (g_cached_branch && cond < 0xe && Supported(inst) &&
            ((inst & 0x0e000000) == 0x0a000000 || (inst & 0x0ffffff0) == 0x012fff10 ||
             (inst & 0x0ffffff0) == 0x012fff30))
            return CachedBranch(inst, pc, cond);
        if (cond != 0xe && cond != 0xf && (Supported(inst) || ViaDyncom(inst))) {
            if (!recording)
                n_cond_uncached++;
            Flush();
            caching = false;
            const Result r = InstrBody(inst, pc, cond);
            caching = true;
            if (r == Result::Next)
                LoadFixed(); // C5: the instruction used the CPU state in memory
            return r;
        }
        return InstrBody(inst, pc, cond);
    }

    // A conditional, non-branching instruction with its guest state cached: a dry run finds the
    // registers and flags it touches, they are loaded (and pinned) before the condition check,
    // so the skip path and the executed path leave the cache in the same state
    Result CachedConditional(u32 inst, u32 pc, u32 cond) {
        if (!recording)
            n_cond_cached++;
        static u32 scratch[InstrReserveWords];
        Emitter real = e;
        e = Emitter(scratch);
        recording = true;
        used = 0;
        Body(inst, pc);
        recording = false;
        e = real;
        const u32 flags = CondFlags(cond);
        const u32 need = used | flags;
        // leave room (the C5 fixed slots are not in the pool): run it uncached
        if (__builtin_popcount(need & ~fixed) > static_cast<int>(pool - kfixed) - 3) {
            Flush();
            caching = false;
            u32* skip = CondSkip(cond);
            Body(inst, pc);
            if (skip)
                e.Bind(skip);
            caching = true;
            LoadFixed();
            return Result::Next;
        }
        pinned = need;
        for (u32 g = 0; g < GuestCount; g++)
            if (need & (1u << g))
                HostReg(g, true);
        u32* skip = CondSkipCached(cond);
        Body(inst, pc);
        e.Bind(skip);
        pinned = 0;
        return Result::Next;
    }

    // J0 (battery key jitcb): a conditional B/BL/BX/BLX tests the cached flags; the taken and the
    // not-taken path each leave from the same compile-time cache state (no flush, no flag reload
    // from memory, and the C5 fixed registers stay in their slots)
    // jitsb: index of the instruction being compiled in its region, and the taken exits that
    // give back budget (patched to n - (index + 1) once the region's length n is known)
    u32 cur_index = 0;
    std::vector<std::pair<u32*, u32>> budget_fixups;

    Result CachedBranch(u32 inst, u32 pc, u32 cond) {
        if (!recording)
            n_cond_branch++;
        const u32 flags = CondFlags(cond);
        pinned = flags;
        for (u32 g = 0; g < GuestCount; g++)
            if (flags & (1u << g))
                HostReg(g, true);
        const CacheState before = SaveCache();
        u32* skip = CondSkipCached(cond);
        pinned = 0;
        if (g_superblock) {
            budget_fixups.emplace_back(e.Ptr(), cur_index + 1);
            e.ADDI(BUDGET, BUDGET, 0); // + the instructions after this one, patched later
        }
        if ((inst & 0x0e000000) == 0x0a000000) {
            const s32 offset = static_cast<s32>(inst << 8) >> 6;
            if (Bit(inst, 24)) {
                e.LoadImm(R4, pc + 4);
                Store(R4, 14);
            }
            ExitTo(pc + 8 + static_cast<u32>(offset));
        } else {
            Load(Bits(inst, 0, 3), R4);
            if (Bit(inst, 5)) { // BLX: the target is read before LR is written
                e.LoadImm(R5, pc + 4);
                Store(R5, 14);
            }
            e.ANDI_(R5, R4, 1);
            e.STW(R5, CPU, o.t);
            e.RLWINM(R4, R4, 0, 0, 30);
            e.STW(R4, CPU, o.reg[15]);
            ExitIndirect();
        }
        e.Bind(skip);
        RestoreCache(before);
        if (g_superblock)
            return Result::Next; // not taken: the region goes on
        ExitTo(pc + 4);
        return Result::Ended;
    }

    static u32 CondFlags(u32 cond) {
        switch (cond) {
        case 0x0: case 0x1: return 1u << F_Z;
        case 0x2: case 0x3: return 1u << F_C;
        case 0x4: case 0x5: return 1u << F_N;
        case 0x6: case 0x7: return 1u << F_V;
        case 0x8: case 0x9: return (1u << F_C) | (1u << F_Z);
        case 0xa: case 0xb: return (1u << F_N) | (1u << F_V);
        default: return (1u << F_N) | (1u << F_V) | (1u << F_Z);
        }
    }

    u32* CondSkipCached(u32 cond) {
        CatScope cat(*this, CatCond);
        const auto h = [this](u32 g) { return R14 + static_cast<u32>(host[g]); };
        switch (cond) {
        case 0x0: e.CMPWI(0, h(F_Z), 0); return e.BC(EQ, true);
        case 0x1: e.CMPWI(0, h(F_Z), 0); return e.BC(EQ, false);
        case 0x2: e.CMPWI(0, h(F_C), 0); return e.BC(EQ, true);
        case 0x3: e.CMPWI(0, h(F_C), 0); return e.BC(EQ, false);
        case 0x4: e.CMPWI(0, h(F_N), 0); return e.BC(EQ, true);
        case 0x5: e.CMPWI(0, h(F_N), 0); return e.BC(EQ, false);
        case 0x6: e.CMPWI(0, h(F_V), 0); return e.BC(EQ, true);
        case 0x7: e.CMPWI(0, h(F_V), 0); return e.BC(EQ, false);
        case 0x8: case 0x9:
            e.ANDC(R0, h(F_C), h(F_Z), true);
            return e.BC(EQ, cond == 0x8);
        case 0xa: case 0xb:
            e.XOR(R0, h(F_N), h(F_V), true);
            return e.BC(EQ, cond == 0xb);
        default:
            e.XOR(R0, h(F_N), h(F_V));
            e.OR(R0, R0, h(F_Z), true);
            return e.BC(EQ, cond == 0xd);
        }
    }

    Result InstrBody(u32 inst, u32 pc, u32 cond) {
        if (cond == 0xf) {
            // PLD: a hint dyncom ignores
            if ((inst & 0xfd70f000) == 0xf550f000)
                return Result::Next;
            if ((inst & 0x0e000000) == 0x0a000000) { // BLX <imm>: to Thumb
                const s32 offset = static_cast<s32>(inst << 8) >> 6;
                e.LoadImm(R4, pc + 4);
                Store(R4, 14);
                e.LI(R4, 1);
                e.STW(R4, CPU, o.t);
                SetPC(pc + 8 + static_cast<u32>(offset) + (Bit(inst, 24) << 1));
                ExitIndirect();
                return Result::Ended;
            }
            return Result::Unsupported;
        }
        if (!Supported(inst))
            return Result::Unsupported;
        // Branches end the region on both paths
        if ((inst & 0x0e000000) == 0x0a000000)
            return Branch(inst, pc, cond);
        if ((inst & 0x0ffffff0) == 0x012fff10 || (inst & 0x0ffffff0) == 0x012fff30)
            return BranchExchange(inst, pc, cond);
        if (Bits(inst, 26, 27) == 1 && Bit(inst, 20) && !Bit(inst, 22) && Bits(inst, 12, 15) == 15) {
            // LDR PC, ...: dyncom sets T from bit 0 and clears it
            u32* skip = CondSkip(cond);
            LoadStore(inst, pc);
            ExitIndirect();
            if (skip) {
                e.Bind(skip);
                ExitTo(pc + 4);
            }
            return Result::Ended;
        }
        if ((inst & 0x0e000000) == 0x08000000 && Bit(inst, 20) && Bit(inst, 15)) {
            // LDM with PC: the region ends either way
            u32* skip = CondSkip(cond);
            BlockTransfer(inst, pc);
            ExitIndirect();
            if (skip) {
                e.Bind(skip);
                ExitTo(pc + 4);
            }
            return Result::Ended;
        }
        if (IsMovePC(inst)) {
            // MOV PC, Rm (returns: MOVEQ PC, LR): PC = Rm as dyncom stores it (DISPATCH masks it)
            u32* skip = CondSkip(cond);
            Load(Bits(inst, 0, 3), R4);
            e.STW(R4, CPU, o.reg[15]);
            ExitIndirect();
            if (skip) {
                e.Bind(skip);
                ExitTo(pc + 4);
            }
            return Result::Ended;
        }
        u32* skip = CondSkip(cond);
        Body(inst, pc);
        if (skip)
            e.Bind(skip);
        return Result::Next;
    }

private:
    // --- what is supported (checked before anything is emitted) ---
    static bool IsMovePC(u32 inst) {
        return (inst & 0x0ffffff0) == 0x01a0f000 && Bits(inst, 0, 3) != 15 && (inst >> 28) != 0xf;
    }

    // MUL/MLA and UMULL/SMULL (no PC operands)
    static bool IsMultiply(u32 inst) {
        if ((inst >> 28) == 0xf)
            return false;
        const bool shortm = (inst & 0x0fc000f0) == 0x00000090;
        const bool longm = (inst & 0x0fa000f0) == 0x00800090;
        if (!shortm && !longm)
            return false;
        const u32 a = Bits(inst, 16, 19), b = Bits(inst, 12, 15), rs = Bits(inst, 8, 11),
                  rm = Bits(inst, 0, 3);
        const bool uses_b = longm || Bit(inst, 21); // RdLo, or MLA's Rn
        return a != 15 && rs != 15 && rm != 15 && !(uses_b && b == 15);
    }

    void Multiply(u32 inst) {
        const u32 a = Bits(inst, 16, 19), b = Bits(inst, 12, 15), rs = Bits(inst, 8, 11),
                  rm = Bits(inst, 0, 3);
        const bool s = Bit(inst, 20);
        Load(rm, R4);
        Load(rs, R5);
        e.MULLW(R6, R4, R5);
        if ((inst & 0x0fc000f0) == 0x00000090) { // MUL Rd(a), MLA Rd(a) = Rm * Rs + Rn(b)
            if (Bit(inst, 21)) {
                Load(b, R7);
                e.ADD(R6, R6, R7);
            }
            StoreReg(R6, a);
            if (s)
                StoreNZ(R6);
            return;
        }
        // UMULL/SMULL RdLo(b), RdHi(a): dyncom writes RdHi, then RdLo
        if (Bit(inst, 22))
            e.MULHW(R7, R4, R5);
        else
            e.MULHWU(R7, R4, R5);
        StoreReg(R7, a);
        StoreReg(R6, b);
        if (s) {
            e.RLWINM(R0, R7, 1, 31, 31);
            Store(R0, F_N);
            e.OR(R8, R6, R7);
            e.CNTLZW(R0, R8);
            e.SRWI(R0, R0, 5);
            Store(R0, F_Z);
        }
    }

    bool Supported(u32 inst) const {
        const u32 op = Bits(inst, 25, 27);
        if (op == 6)
            return g_vfp_ldst && VfpLoadStoreSupported(inst);
        if (g_vfp_cdp && VfpCdpSupported(inst))
            return true;
        if (g_vfp_fast && o.extreg >= 0 && o.extreg + 4 * 64 < 32760 && o.fpscr >= 0 &&
            o.fpscr < 32760 && VfpBitsSupported(inst))
            return true;
        if (g_vfp_fast && o.extreg >= 0 && o.extreg + 4 * 64 < 32760 && o.fpscr >= 0 &&
            o.fpscr < 32760 && VfpFastSupported(inst))
            return true;
        if (g_vfp_cmp && o.extreg >= 0 && o.extreg + 4 * 64 < 32760 && o.fpscr >= 0 &&
            o.fpscr < 32760 && VfpCmpSupported(inst))
            return true;
        if (g_vfp_mla && o.extreg >= 0 && o.extreg + 4 * 64 < 32760 && o.fpscr >= 0 &&
            o.fpscr < 32760 && VfpMlaSupported(inst))
            return true;
        if (g_vfp_cvt && o.extreg >= 0 && o.extreg + 4 * 64 < 32760 && o.fpscr >= 0 &&
            o.fpscr < 32760 && (VfpCvtSupported(inst) || VfpCvtToIntSupported(inst)))
            return true;
        if (g_vfp_move && o.extreg >= 0 && o.extreg + 4 * 64 < 32760 && o.fpscr >= 0 &&
            o.fpscr < 32760 && VfpMoveSupported(inst))
            return true;
        if (IsMovePC(inst))
            return true;
        if (IsMultiply(inst))
            return true;
        if ((inst & 0x0e000000) == 0x0a000000)
            return true;
        if ((inst & 0x0ffffff0) == 0x012fff10 || (inst & 0x0ffffff0) == 0x012fff30)
            return Bits(inst, 0, 3) != 15;
        if (inst == 0xe320f000 || (inst & 0x0fffffff) == 0x0320f000) // NOP
            return true;
        if ((inst & 0x0fff0ff0) == 0x016f0f10) // CLZ
            return Bits(inst, 12, 15) != 15 && Bits(inst, 0, 3) != 15;
        if ((inst & 0x0f8f03f0) == 0x068f0070) { // SXTB/SXTH/UXTB/UXTH (no add)
            const u32 op1 = Bits(inst, 20, 22);
            return (op1 == 2 || op1 == 3 || op1 == 6 || op1 == 7) &&
                   Bits(inst, 12, 15) != 15 && Bits(inst, 0, 3) != 15;
        }
        if (op == 0 || op == 1)
            return DataProcessingSupported(inst) || ExtraLoadStoreSupported(inst);
        if (op == 2 || op == 3)
            return LoadStoreSupported(inst);
        if (op == 4)
            return BlockTransferSupported(inst);
        return false;
    }

    bool DataProcessingSupported(u32 inst) const {
        const bool imm = Bit(inst, 25);
        if (!imm && Bit(inst, 4)) // register-shifted operands, multiplies, extra loads/stores
            return false;
        const u32 opcode = Bits(inst, 21, 24);
        const bool s = Bit(inst, 20);
        if (opcode >= 8 && opcode <= 11 && !s) // MRS/MSR/... live here
            return false;
        const u32 rd = Bits(inst, 12, 15);
        const bool writes_rd = opcode < 8 || opcode > 11;
        return !(writes_rd && rd == 15);
    }

    bool ExtraLoadStoreSupported(u32 inst) const {
        if (Bits(inst, 25, 27) != 0 || !Bit(inst, 7) || !Bit(inst, 4))
            return false;
        const u32 sh = Bits(inst, 5, 6);
        const bool load = Bit(inst, 20);
        if (sh == 0 || (!load && sh != 1)) // multiplies/SWP, LDRD/STRD
            return false;
        const bool p = Bit(inst, 24), w = Bit(inst, 21), imm = Bit(inst, 22);
        const u32 rn = Bits(inst, 16, 19), rd = Bits(inst, 12, 15), rm = Bits(inst, 0, 3);
        if (!p && w)
            return false;
        if (rd == 15 || (!imm && rm == 15))
            return false;
        const bool writeback = !p || w;
        if (writeback && (rn == 15 || rn == rd))
            return false;
        return true;
    }

    bool LoadStoreSupported(u32 inst) const {
        const bool reg = Bit(inst, 25);
        if (reg && Bit(inst, 4)) // media instructions
            return false;
        const bool p = Bit(inst, 24), w = Bit(inst, 21);
        const u32 rn = Bits(inst, 16, 19), rd = Bits(inst, 12, 15), rm = Bits(inst, 0, 3);
        if (!p && w) // LDRT/STRT
            return false;
        const bool pc_load = rd == 15 && Bit(inst, 20) && !Bit(inst, 22);
        if ((rd == 15 && !pc_load) || (reg && rm == 15))
            return false;
        const bool writeback = !p || w;
        if (writeback && (rn == 15 || rn == rd))
            return false;
        return true;
    }

    // VLDR/VSTR, and VLDM/VSTM (incl. VPUSH/VPOP) in the IA and DB! forms: words to or from
    // consecutive ExtReg entries, as dyncom's handlers do them (little-endian mode)
    bool VfpLoadStoreSupported(u32 inst) const {
        const u32 cp = Bits(inst, 8, 11);
        if (cp != 10 && cp != 11)
            return false;
        if (o.extreg < 0 || o.extreg + 4 * 64 > 32760)
            return false;
        const bool p = Bit(inst, 24), u = Bit(inst, 23), w = Bit(inst, 21), single = cp == 10;
        const u32 rn = Bits(inst, 16, 19), imm8 = Bits(inst, 0, 7);
        const u32 first = VfpFirstWord(inst);
        if (p && !w) // VLDR/VSTR
            return first + (single ? 1 : 2) <= 64;
        if (!((!p && u) || (p && !u && w))) // VMOV pairs, undefined forms
            return false;
        if (rn == 15 || imm8 == 0 || (!single && (imm8 & 1))) // PC base, FLDMX/FSTMX
            return false;
        return first + imm8 <= 64;
    }

    // VFP data processing that dyncom runs as cpdo + exception update (VFPv2 opcodes only; not
    // VMOV register/immediate, which have their own handlers)
    static bool VfpCdpSupported(u32 inst) {
        if (Bits(inst, 24, 27) != 0xe || Bit(inst, 4) || (inst >> 28) == 0xf)
            return false;
        const u32 cp = Bits(inst, 8, 11);
        if (cp != 10 && cp != 11)
            return false;
        const u32 opc = (Bit(inst, 23) << 2) | (Bit(inst, 21) << 1) | Bit(inst, 20);
        if (opc <= 4) // VMLA/VMLS, VNMLS/VNMLA, VMUL/VNMUL, VADD/VSUB, VDIV
            return !(opc == 4 && Bit(inst, 6)); // (VDIV has op bit 6 clear)
        if (opc != 7)
            return false; // VFPv4 fused multiply-adds
        if (!Bit(inst, 6))
            return false; // VMOV immediate (VFPv3)
        switch (Bits(inst, 16, 19)) {
        case 0x0: return Bit(inst, 7); // VABS (bit 7 clear: VMOV register)
        case 0x1: return true;         // VNEG, VSQRT
        case 0x4: case 0x5: return true; // VCMP(E), with zero
        case 0x7: return Bit(inst, 7);  // VCVT double <-> single
        case 0x8: return true;          // VCVT integer -> float
        case 0xc: case 0xd: return true; // VCVT(R) float -> integer
        default: return false;          // half precision, fixed point (VFPv3)
        }
    }

    // Single-precision VADD/VSUB/VMUL/VNMUL/VDIV natively when FPSCR is plain (no vector length/stride,
    // round to nearest) and the operands and the result are normal numbers: then PowerPC's
    // single-precision result is the IEEE one dyncom's soft float computes, and its FI bit says
    // whether to raise IXC. Anything else goes through JitVfpCdp (exact) with the inputs untouched.
    // VMOV register (dyncom's VMOVR: one register, single or double, whatever FPSCR.LEN says) and
    // single-precision VABS/VNEG (cpdo's fabs/fneg: sign-bit operations, no exceptions; native
    // only for a scalar FPSCR, else cpdo for the short vector)
    static bool VfpBitsSupported(u32 inst) {
        if ((inst >> 28) == 0xf || Bits(inst, 24, 27) != 0xe || Bit(inst, 4) || !Bit(inst, 6))
            return false;
        const u32 cp = Bits(inst, 8, 11);
        if ((cp != 10 && cp != 11) || (Bits(inst, 20, 23) & 0xb) != 0xb)
            return false;
        const u32 op2 = Bits(inst, 16, 19);
        if (op2 == 0 && !Bit(inst, 7))
            return true; // VMOV register
        return cp == 10 && ((op2 == 0 && Bit(inst, 7)) || (op2 == 1 && !Bit(inst, 7))); // VABS, VNEG
    }

    void VfpBits(u32 inst) {
        const bool single = Bits(inst, 8, 11) == 10;
        const u32 vd = Bits(inst, 12, 15), vm = Bits(inst, 0, 3);
        const u32 d = single ? (vd << 1 | Bit(inst, 22)) : 2 * (vd | (Bit(inst, 22) << 4));
        const u32 m = single ? (vm << 1 | Bit(inst, 5)) : 2 * (vm | (Bit(inst, 5) << 4));
        const s32 sd = o.extreg + static_cast<s32>(4 * d), sm = o.extreg + static_cast<s32>(4 * m);
        if (Bits(inst, 16, 19) == 0 && !Bit(inst, 7)) {
            if (!single) { // high word first, as VMOVR
                e.LWZ(R4, CPU, sm + 4);
                e.STW(R4, CPU, sd + 4);
            }
            e.LWZ(R4, CPU, sm);
            e.STW(R4, CPU, sd);
            return;
        }
        e.LWZ(R4, CPU, o.fpscr);
        e.ANDIS_(R0, R4, 0x0037); // LEN, STRIDE
        u32* vector = e.BC(EQ, false);
        e.LWZ(R4, CPU, sm);
        if (Bits(inst, 16, 19) == 0)
            e.RLWINM(R4, R4, 0, 1, 31); // VABS
        else
            e.XORIS(R4, R4, 0x8000); // VNEG
        e.STW(R4, CPU, sd);
        VfpFallback({vector}, inst);
    }

    static bool VfpFastSupported(u32 inst) {
        if ((inst >> 28) == 0xf || Bits(inst, 24, 27) != 0xe || Bit(inst, 4) || Bits(inst, 8, 11) != 10)
            return false;
        const u32 opc = (Bit(inst, 23) << 2) | (Bit(inst, 21) << 1) | Bit(inst, 20);
        return opc == 3 || opc == 2 || (opc == 4 && !Bit(inst, 6)); // VADD/VSUB, VMUL/VNMUL, VDIV
    }

    void VfpFast(u32 inst) {
        const u32 opc = (Bit(inst, 23) << 2) | (Bit(inst, 21) << 1) | Bit(inst, 20);
        const auto slot = [this](u32 s) { return o.extreg + static_cast<s32>(4 * s); };
        const s32 sd = slot((Bits(inst, 12, 15) << 1) | Bit(inst, 22));
        const s32 sn = slot((Bits(inst, 16, 19) << 1) | Bit(inst, 7));
        const s32 sm = slot((Bits(inst, 0, 3) << 1) | Bit(inst, 5));
        if (g_vfp_relaxed) {
            // vfprelaxed (G3): plain FPSCR -> the FPU result as it is (vector / rounding modes
            // still go to dyncom)
            e.LWZ(R4, CPU, o.fpscr);
            e.ANDIS_(R0, R4, 0x00f7);
            u32* vector = e.BC(EQ, false);
            e.LFS(1, CPU, sn);
            e.LFS(2, CPU, sm);
            if (opc == 4)
                e.FDIVS(3, 1, 2);
            else if (opc == 2)
                e.FMULS(3, 1, 2);
            else if (Bit(inst, 6))
                e.FSUBS(3, 1, 2);
            else
                e.FADDS(3, 1, 2);
            if (opc == 2 && Bit(inst, 6))
                e.FNEG(3, 3); // VNMUL
            e.STFS(3, CPU, sd);
            VfpFallback({vector}, inst);
            return;
        }
        u32* slow[4];
        e.LWZ(R4, CPU, o.fpscr);
        e.ANDIS_(R0, R4, 0x00f7); // LEN, STRIDE, RMode
        slow[0] = e.BC(EQ, false);
        // exponent 1..254 (no zero, denormal, infinity or NaN)
        const auto normal = [this](u32 reg) {
            e.RLWINM(R6, reg, 9, 24, 31);
            e.ADDI(R6, R6, -1);
            e.CMPLWI(0, R6, 253);
            return e.BC(GT, true);
        };
        // ... or +-0: zero operands give exact results (+-0 or the other operand) on both sides,
        // with IEEE's signs of zero for round to nearest, and no exceptions
        const auto normal_or_zero = [this, &normal](u32 reg) {
            e.RLWINM(R0, reg, 0, 1, 31, true);
            u32* zero = e.BC(EQ, true);
            u32* bad = normal(reg);
            e.Bind(zero);
            return bad;
        };
        e.LWZ(R5, CPU, sn);
        slow[1] = normal_or_zero(R5);
        e.LWZ(R5, CPU, sm);
        slow[2] = opc == 4 ? normal(R5) : normal_or_zero(R5); // (a zero divisor: DZC)
        e.LFS(1, CPU, sn);
        e.LFS(2, CPU, sm);
        if (opc == 4)
            e.FDIVS(3, 1, 2);
        else if (opc == 2)
            e.FMULS(3, 1, 2);
        else if (Bit(inst, 6))
            e.FSUBS(3, 1, 2);
        else
            e.FADDS(3, 1, 2);
        e.MFFS(4);
        e.STFD(4, R1, 80);
        e.STFS(3, R1, 88);
        e.LWZ(R8, R1, 88);
        if (opc == 2 && Bit(inst, 6))
            e.XORIS(R8, R8, 0x8000); // VNMUL: dyncom negates before rounding (symmetric)
        e.LWZ(R9, R1, 84);
        e.RLWINM(R9, R9, 0, 14, 14, true); // FPSCR[FI]: the result was rounded
        // A zero result only when it is exact by construction: a zero factor (VMUL), a zero dividend (VDIV), or
        // operands of equal magnitude that cancel (VADD/VSUB); anything else is an underflow (flags differ,
        // and the host's FPSCR[NI] could flush it), so dyncom computes it
        e.RLWINM(R0, R8, 0, 1, 31, true);
        u32* nonzero = e.BC(EQ, false);
        e.LWZ(R5, CPU, sn);
        e.LWZ(R6, CPU, sm);
        e.RLWINM(R5, R5, 0, 1, 31);
        e.RLWINM(R6, R6, 0, 1, 31);
        u32* underflow;
        if (opc == 4) {
            e.CMPWI(0, R5, 0); // 0 / x
            underflow = e.BC(EQ, false);
        } else if (opc == 2) {
            e.CMPWI(0, R5, 0);
            u32* factor_zero = e.BC(EQ, true);
            e.CMPWI(0, R6, 0);
            underflow = e.BC(EQ, false);
            e.Bind(factor_zero);
        } else {
            e.CMPW(0, R5, R6);
            underflow = e.BC(EQ, false);
        }
        e.STW(R8, CPU, sd);
        u32* zero_done = e.B();
        e.Bind(nonzero);
        slow[3] = normal(R8);
        e.STW(R8, CPU, sd);
        e.CMPWI(0, R9, 0);
        u32* exact = e.BC(EQ, true);
        e.ORI(R4, R4, 0x10); // FPSCR_IXC
        e.STW(R4, CPU, o.fpscr);
        e.Bind(exact);
        VfpFallback({slow[0], slow[1], slow[2], slow[3], underflow}, inst);
        e.Bind(zero_done);
    }

    // VMLA/VMLS/VNMLS/VNMLA.F32 (dyncom's multiply_accumulate: a = +-d, p = +-(n*m), a + p rounded
    // once; bit 20 negates d, bit 6 the product), natively in the two exact cases (plain FPSCR,
    // operands normal or +-0):
    // - a zero factor: p = +-0, so the result is a, or for a zero a the IEEE sum of two zeros
    //   (that zero if the signs agree, else +0); integer code, no exceptions
    // - a zero accumulator, normal factors: dyncom's add of a zero passes the jammed product
    //   through, so the result is its VMUL (fmuls for a normal result, IXC from FPSCR[FI])
    // All-normal operands: JitVmlaNormal, dyncom's steps in plain C (exact, no native form).
    // Anything else goes to JitVfpCdp with the inputs untouched.
    static bool VfpMlaSupported(u32 inst) {
        return (inst >> 28) != 0xf && (inst & 0x0fa00f10) == 0x0e000a00;
    }

    void VfpMla(u32 inst) {
        const auto slot = [this](u32 s) { return o.extreg + static_cast<s32>(4 * s); };
        const s32 sd = slot((Bits(inst, 12, 15) << 1) | Bit(inst, 22));
        const s32 sn = slot((Bits(inst, 16, 19) << 1) | Bit(inst, 7));
        const s32 sm = slot((Bits(inst, 0, 3) << 1) | Bit(inst, 5));
        const bool neg_acc = Bit(inst, 20), neg_product = Bit(inst, 6);
        if (g_vfp_relaxed && g_vfp_relaxed_mla) {
            // vfprelaxed (G3): rounded once, as dyncom's multiply_accumulate (fused PowerPC ops)
            e.LWZ(R4, CPU, o.fpscr);
            e.ANDIS_(R0, R4, 0x00f7);
            u32* vector = e.BC(EQ, false);
            e.LFS(1, CPU, sn);
            e.LFS(2, CPU, sm);
            e.LFS(5, CPU, sd);
            if (!neg_acc && !neg_product)
                e.FMADDS(6, 1, 2, 5); // VMLA d + n*m
            else if (!neg_acc)
                e.FNMSUBS(6, 1, 2, 5); // VMLS d - n*m
            else if (!neg_product)
                e.FMSUBS(6, 1, 2, 5); // VNMLS n*m - d
            else
                e.FNMADDS(6, 1, 2, 5); // VNMLA -(d + n*m)
            e.STFS(6, CPU, sd);
            u32* done = e.B();
            e.Bind(vector);
            e.MR(R3, CPU);
            e.LoadImm(R4, inst);
            e.CallAbs(reinterpret_cast<const void*>(&JitVfpCdp));
            e.Bind(done);
            return;
        }
        std::vector<u32*> slow;
        e.LWZ(R4, CPU, o.fpscr);
        e.ANDIS_(R0, R4, 0x00f7); // LEN, STRIDE, RMode
        slow.push_back(e.BC(EQ, false));
        e.LWZ(R5, CPU, sd);
        e.LWZ(R6, CPU, sn);
        e.LWZ(R7, CPU, sm);
        for (const u32 reg : {R5, R6, R7}) { // each normal or +-0
            e.RLWINM(R0, reg, 0, 1, 31, true);
            u32* zero = e.BC(EQ, true);
            e.RLWINM(R10, reg, 9, 24, 31);
            e.ADDI(R10, R10, -1);
            e.CMPLWI(0, R10, 253);
            slow.push_back(e.BC(GT, true));
            e.Bind(zero);
        }
        e.RLWINM(R0, R6, 0, 1, 31, true);
        u32* factor_zero1 = e.BC(EQ, true);
        e.RLWINM(R0, R7, 0, 1, 31, true);
        u32* factor_zero2 = e.BC(EQ, true);
        e.RLWINM(R0, R5, 0, 1, 31, true);
        u32* general = e.BC(EQ, false); // all normal: JitVmlaNormal (exact soft float)
        // zero accumulator: the product, rounded once
        e.LFS(1, CPU, sn);
        e.LFS(2, CPU, sm);
        e.FMULS(3, 1, 2);
        e.MFFS(4);
        e.STFD(4, R1, 80);
        e.STFS(3, R1, 88);
        e.LWZ(R8, R1, 88);
        e.RLWINM(R10, R8, 9, 24, 31);
        e.ADDI(R10, R10, -1);
        e.CMPLWI(0, R10, 253);
        slow.push_back(e.BC(GT, true)); // overflow or underflow
        if (neg_product)
            e.XORIS(R8, R8, 0x8000);
        e.STW(R8, CPU, sd);
        e.LWZ(R9, R1, 84);
        e.RLWINM(R9, R9, 0, 14, 14, true); // FPSCR[FI]
        u32* exact = e.BC(EQ, true);
        e.ORI(R4, R4, 0x10); // FPSCR_IXC
        e.STW(R4, CPU, o.fpscr);
        e.Bind(exact);
        u32* done1 = e.B();
        // zero factor: a, or the sum of two zeros
        e.Bind(factor_zero1);
        e.Bind(factor_zero2);
        if (neg_acc)
            e.XORIS(R9, R5, 0x8000);
        else
            e.MR(R9, R5);
        e.RLWINM(R0, R9, 0, 1, 31, true);
        u32* store1 = e.BC(EQ, false); // a nonzero
        e.XOR(R8, R6, R7);
        if (neg_product)
            e.XORIS(R8, R8, 0x8000);
        e.XOR(R0, R9, R8);
        e.RLWINM(R0, R0, 0, 0, 0, true);
        u32* store2 = e.BC(EQ, true); // same signs: that zero
        e.LI(R9, 0);                  // opposite signs: +0 (round to nearest)
        e.Bind(store1);
        e.Bind(store2);
        e.STW(R9, CPU, sd);
        u32* done2 = e.B();
        e.Bind(general);
        u32* done3 = nullptr;
        if (!g_vmla_hw) {
            e.MR(R3, CPU);
            e.LoadImm(R4, inst);
            e.CallAbs(reinterpret_cast<const void*>(&JitVmlaNormal));
            e.CMPWI(0, R3, 0);
            done3 = e.BC(EQ, false);
        } else {
            // V1 (vmlahw, ARM's non-fused VMLA as on a real 3DS): p = fmuls(n, m) rounded, then
            // the sum rounded (negations exact: VMLS d - p, VNMLS p - d, VNMLA -(d + p) with an
            // exact zero made +0). A non-normal product or result: the slow path, inputs untouched.
            e.LFS(1, CPU, sn);
            e.LFS(2, CPU, sm);
            e.FMULS(3, 1, 2);
            e.MFFS(4);
            e.STFD(4, R1, 80);
            e.STFS(3, R1, 88);
            e.LWZ(R8, R1, 88);
            e.RLWINM(R10, R8, 9, 24, 31);
            e.ADDI(R10, R10, -1);
            e.CMPLWI(0, R10, 253);
            slow.push_back(e.BC(GT, true)); // product overflow or underflow
            e.LWZ(R9, R1, 84);
            e.RLWINM(R9, R9, 0, 14, 14); // FPSCR[FI] of the multiply
            e.LFS(5, CPU, sd);
            if (!neg_acc && !neg_product)
                e.FADDS(6, 5, 3);
            else if (!neg_acc)
                e.FSUBS(6, 5, 3);
            else if (!neg_product)
                e.FSUBS(6, 3, 5);
            else
                e.FADDS(6, 5, 3); // negated below
            e.MFFS(4);
            e.STFD(4, R1, 80);
            e.STFS(6, R1, 88);
            e.LWZ(R8, R1, 88);
            e.RLWINM(R0, R8, 0, 1, 31, true);
            u32* zero = e.BC(EQ, true);
            e.RLWINM(R10, R8, 9, 24, 31);
            e.ADDI(R10, R10, -1);
            e.CMPLWI(0, R10, 253);
            slow.push_back(e.BC(GT, true)); // result overflow or underflow
            if (neg_acc && neg_product)
                e.XORIS(R8, R8, 0x8000);
            u32* nonzero = e.B();
            e.Bind(zero);
            if (neg_acc && neg_product)
                e.LI(R8, 0); // -d - p exactly zero: +0 (round to nearest)
            e.Bind(nonzero);
            e.LWZ(R10, R1, 84);
            e.RLWINM(R10, R10, 0, 14, 14); // FPSCR[FI] of the add
            e.OR(R9, R9, R10, true);
            e.STW(R8, CPU, sd);
            u32* exact2 = e.BC(EQ, true);
            e.ORI(R4, R4, 0x10); // FPSCR_IXC
            e.STW(R4, CPU, o.fpscr);
            e.Bind(exact2);
            done3 = e.B();
        }
        for (u32* b : slow)
            e.Bind(b);
        e.MR(R3, CPU);
        e.LoadImm(R4, inst);
        e.CallAbs(reinterpret_cast<const void*>(&JitVfpCdp));
        e.Bind(done1);
        e.Bind(done2);
        e.Bind(done3);
    }

    // VCVT.F32.S32/U32 Sd, Sm (dyncom's fsito/fuito: the integer rounded once by FPSCR's mode,
    // IXC when inexact, never denormal), natively for round to nearest: the integer exactly as a
    // double (2^52 magic), then frsp (round to nearest, FPSCR[FI] when inexact)
    static bool VfpCvtSupported(u32 inst) {
        return (inst >> 28) != 0xf && (inst & 0x0fbf0f50) == 0x0eb80a40;
    }

    void VfpCvt(u32 inst) {
        const s32 sd = o.extreg + static_cast<s32>(4 * ((Bits(inst, 12, 15) << 1) | Bit(inst, 22)));
        const s32 sm = o.extreg + static_cast<s32>(4 * ((Bits(inst, 0, 3) << 1) | Bit(inst, 5)));
        const bool is_signed = Bit(inst, 7);
        e.LWZ(R4, CPU, o.fpscr);
        e.ANDIS_(R0, R4, 0x00c0); // RMode
        u32* slow = e.BC(EQ, false);
        e.LWZ(R5, CPU, sm);
        if (is_signed)
            e.XORIS(R5, R5, 0x8000);
        e.LIS(R6, 0x4330);
        e.STW(R6, R1, 80);
        e.STW(R5, R1, 84);
        e.STW(R6, R1, 88);
        e.LoadImm(R7, is_signed ? 0x80000000u : 0u);
        e.STW(R7, R1, 92);
        e.LFD(1, R1, 80);
        e.LFD(2, R1, 88);
        e.FSUB(3, 1, 2);
        e.FRSP(3, 3);
        e.MFFS(4);
        e.STFD(4, R1, 80);
        e.STFS(3, R1, 88);
        e.LWZ(R8, R1, 88);
        e.STW(R8, CPU, sd);
        e.LWZ(R9, R1, 84);
        e.RLWINM(R9, R9, 0, 14, 14, true); // FPSCR[FI]
        u32* exact = e.BC(EQ, true);
        e.ORI(R4, R4, 0x10); // FPSCR_IXC
        e.STW(R4, CPU, o.fpscr);
        e.Bind(exact);
        VfpFallback({slow}, inst);
    }

    // VCVT.S32/U32.F32 Sd, Sm toward zero (dyncom's ftosiz/ftouiz: truncation, IXC for a
    // fraction, IOC from 2^31 up, IDC for a denormal), natively for +-0 and normal inputs below
    // 2^31 (U32: no sign bit): fctiwz, with IXC from FPSCR[FI]
    static bool VfpCvtToIntSupported(u32 inst) {
        return (inst >> 28) != 0xf && (inst & 0x0fbe0fd0) == 0x0ebc0ac0;
    }

    void VfpCvtToInt(u32 inst) {
        const s32 sd = o.extreg + static_cast<s32>(4 * ((Bits(inst, 12, 15) << 1) | Bit(inst, 22)));
        const s32 sm = o.extreg + static_cast<s32>(4 * ((Bits(inst, 0, 3) << 1) | Bit(inst, 5)));
        const bool is_signed = Bit(inst, 16);
        std::vector<u32*> slow;
        e.LWZ(R5, CPU, sm);
        if (!is_signed) {
            e.CMPWI(0, R5, 0);
            slow.push_back(e.BC(LT, true));
        }
        e.RLWINM(R0, R5, 0, 1, 31, true);
        u32* zero = e.BC(EQ, true);
        e.RLWINM(R6, R5, 9, 24, 31); // exponent 1..157
        e.ADDI(R6, R6, -1);
        e.CMPLWI(0, R6, 156);
        slow.push_back(e.BC(GT, true));
        e.Bind(zero);
        e.LFS(1, CPU, sm);
        e.FCTIWZ(2, 1);
        e.MFFS(4);
        e.STFD(4, R1, 80);
        e.STFD(2, R1, 88);
        e.LWZ(R8, R1, 92);
        e.STW(R8, CPU, sd);
        e.LWZ(R9, R1, 84);
        e.RLWINM(R9, R9, 0, 14, 14, true); // FPSCR[FI]
        u32* exact = e.BC(EQ, true);
        e.LWZ(R4, CPU, o.fpscr);
        e.ORI(R4, R4, 0x10); // FPSCR_IXC
        e.STW(R4, CPU, o.fpscr);
        e.Bind(exact);
        u32* done = e.B();
        for (u32* b : slow)
            e.Bind(b);
        e.MR(R3, CPU);
        e.LoadImm(R4, inst);
        e.CallAbs(reinterpret_cast<const void*>(&JitVfpCdp));
        e.Bind(done);
    }

    // VCMP(E).F32 Sd, Sm / #0: dyncom's vfp_compare on anything but a NaN is an integer compare of
    // the bit patterns (+-0 equal, no flush, no exceptions) that sets FPSCR NZCV; a NaN goes to
    // JitVfpCdp (C+V and IOC)
    static bool VfpCmpSupported(u32 inst) {
        return (inst >> 28) != 0xf && (inst & 0x0fbe0f50) == 0x0eb40a40;
    }

    void VfpCmp(u32 inst) {
        const s32 sd = o.extreg + static_cast<s32>(4 * ((Bits(inst, 12, 15) << 1) | Bit(inst, 22)));
        const s32 sm = o.extreg + static_cast<s32>(4 * ((Bits(inst, 0, 3) << 1) | Bit(inst, 5)));
        const bool with_zero = Bit(inst, 16);
        u32* slow[2] = {nullptr, nullptr};
        e.LoadImm(R0, 0x7f800000);
        // ordered key: magnitude, negated for a negative sign (both zeros are 0)
        const auto key = [this, &slow](u32 reg, u32 k, int i) {
            e.RLWINM(k, reg, 0, 1, 31);
            e.CMPLW(0, k, R0);
            slow[i] = e.BC(GT, true); // NaN
            e.SRAWI(R9, reg, 31);
            e.XOR(k, k, R9);
            e.SUBF(k, R9, k); // k - mask
        };
        e.LWZ(R5, CPU, sd);
        key(R5, R7, 0);
        if (with_zero) {
            e.LI(R8, 0);
        } else {
            e.LWZ(R6, CPU, sm);
            key(R6, R8, 1);
        }
        e.CMPW(0, R7, R8);
        e.LoadImm(R10, 0x20000000); // d > m: C
        u32* set1 = e.BC(GT, true);
        e.LoadImm(R10, 0x80000000); // d < m: N
        u32* set2 = e.BC(LT, true);
        e.LoadImm(R10, 0x60000000); // equal: Z, C
        e.Bind(set1);
        e.Bind(set2);
        e.LWZ(R4, CPU, o.fpscr);
        e.RLWINM(R4, R4, 0, 4, 31);
        e.OR(R4, R4, R10);
        e.STW(R4, CPU, o.fpscr);
        u32* done = e.B();
        for (u32* b : slow)
            if (b)
                e.Bind(b);
        e.MR(R3, CPU);
        e.LoadImm(R4, inst);
        e.CallAbs(reinterpret_cast<const void*>(&JitVfpCdp));
        e.Bind(done);
    }

    // VMOV Rt <-> Sn and VMRS from FPSCR (Rt, or APSR_nzcv): bit moves, as dyncom's VMOVBRS and
    // VMRS handlers do them
    static bool VfpMoveSupported(u32 inst) {
        if ((inst >> 28) == 0xf)
            return false;
        if ((inst & 0x0fe00f7f) == 0x0e000a10)
            return Bits(inst, 12, 15) != 15;
        return (inst & 0x0fff0fff) == 0x0ef10a10;
    }

    void VfpMove(u32 inst) {
        const u32 rt = Bits(inst, 12, 15);
        if ((inst & 0x0fe00f7f) == 0x0e000a10) {
            const s32 slot = o.extreg + static_cast<s32>(4 * ((Bits(inst, 16, 19) << 1) | Bit(inst, 7)));
            if (Bit(inst, 20)) {
                e.LWZ(R4, CPU, slot);
                StoreReg(R4, rt);
            } else {
                Load(rt, R4);
                e.STW(R4, CPU, slot);
            }
            return;
        }
        e.LWZ(R4, CPU, o.fpscr);
        if (rt != 15) {
            StoreReg(R4, rt);
            return;
        }
        e.RLWINM(R5, R4, 1, 31, 31);
        Store(R5, F_N);
        e.RLWINM(R5, R4, 2, 31, 31);
        Store(R5, F_Z);
        e.RLWINM(R5, R4, 3, 31, 31);
        Store(R5, F_C);
        e.RLWINM(R5, R4, 4, 31, 31);
        Store(R5, F_V);
    }

    static u32 VfpFirstWord(u32 inst) {
        const u32 vd = Bits(inst, 12, 15), d = Bit(inst, 22);
        return Bits(inst, 8, 11) == 10 ? (vd << 1 | d) : 2 * (vd | (d << 4));
    }

    void VfpLoadStore(u32 inst, u32 pc) {
        const bool p = Bit(inst, 24), u = Bit(inst, 23), w = Bit(inst, 21), load = Bit(inst, 20);
        const bool single = Bits(inst, 8, 11) == 10, vldr = p && !w;
        const u32 rn = Bits(inst, 16, 19), imm32 = Bits(inst, 0, 7) * 4;
        const u32 first = VfpFirstWord(inst);
        const u32 words = vldr ? (single ? 1 : 2) : Bits(inst, 0, 7);
        if (g_vfp_addr && vldr && words == 1) {
            // jitvaddr: VLDR/VSTR of one word: the address straight into r5 (one addi from Rn's
            // cached register, or a constant for PC-relative), no MADDR bookkeeping
            const s32 off = u ? static_cast<s32>(imm32) : -static_cast<s32>(imm32);
            {
                CatScope cat_a(*this, CatAddr);
                if (rn == 15) {
                    e.LoadImm(R5, (pc & ~3u) + 8 + static_cast<u32>(off));
                } else {
                    const u32 pin_save = pinned;
                    const u32 base = Fwd() ? Src(rn, pc, R5, false) : (Load(rn, R5), R5);
                    e.ADDI(R5, base, off);
                    pinned = pin_save;
                }
            }
            const s32 slot = o.extreg + static_cast<s32>(4 * first);
            if (load) {
                EmitRead(4, pc);
                e.STW(R8, CPU, slot);
            } else {
                e.LWZ(R8, CPU, slot);
                EmitWrite(4, pc);
            }
            return;
        }
        if (rn == 15)
            e.LoadImm(OLDBASE, (pc & ~3u) + 8);
        else
            Load(rn, OLDBASE);
        e.LoadImm(R10, imm32);
        if (vldr && u)
            e.ADD(MADDR, OLDBASE, R10);
        else if (u)
            e.MR(MADDR, OLDBASE);
        else
            e.SUBF(MADDR, R10, OLDBASE);
        std::vector<u32*> slow;
        u32* done = nullptr;
        if (g_fast_ldm && words >= 2) {
            FastRunCheck(words, slow);
            for (u32 i = 0; i < words; i++) {
                const s32 slot = o.extreg + static_cast<s32>(4 * (first + i));
                if (load) {
                    e.LWBRX(R8, R0, R6);
                    e.STW(R8, CPU, slot);
                } else {
                    e.LWZ(R8, CPU, slot);
                    e.STWBRX(R8, R0, R6);
                }
                if (i + 1 < words)
                    e.ADDI(R6, R6, 4);
            }
            done = e.B();
            for (u32* b : slow)
                e.Bind(b);
        }
        for (u32 i = 0; i < words; i++) {
            e.MR(R5, MADDR);
            const s32 slot = o.extreg + static_cast<s32>(4 * (first + i));
            if (load) {
                EmitRead(4, pc);
                e.STW(R8, CPU, slot);
            } else {
                e.LWZ(R8, CPU, slot);
                EmitWrite(4, pc);
            }
            e.ADDI(MADDR, MADDR, 4);
        }
        if (done)
            e.Bind(done);
        if (!vldr && w) {
            e.LoadImm(R10, imm32);
            if (u)
                e.ADD(R4, OLDBASE, R10);
            else
                e.SUBF(R4, R10, OLDBASE);
            StoreReg(R4, rn);
        }
    }

    bool BlockTransferSupported(u32 inst) const {
        const u32 rn = Bits(inst, 16, 19);
        const u32 list = Bits(inst, 0, 15);
        if (Bit(inst, 22) || rn == 15 || list == 0) // user-bank / exception-return forms
            return false;
        if (!Bit(inst, 20) && Bit(inst, 15)) // STM with PC
            return false;
        return true;
    }

    // --- registers and flags ---
    void LoadReg(u32 dst, u32 r, u32 pc) {
        if (r == 15)
            e.LoadImm(dst, pc + 8);
        else
            Load(r, dst);
    }
    void StoreReg(u32 src, u32 r) {
        Store(src, r);
    }
    // C8h (jitfwd): a guest register's cached host register as a source operand (pinned while
    // the instruction runs; the caller restores `pinned`), or tmp loaded the usual way
    bool Fwd() const {
        return g_fwd && caching;
    }
    // (pin = false: used right away, before any other cache operation; LDM/STM lists are too
    // long to pin every register)
    u32 Src(u32 r, u32 pc, u32 tmp, bool pin = true) {
        if (!Fwd() || r == 15) {
            LoadReg(tmp, r, pc);
            return tmp;
        }
        const u32 h = HostReg(r, true);
        if (!recording && pin)
            pinned |= 1u << r;
        return h;
    }
    // ...and as the destination: written directly (marked dirty), or tmp for Done to store
    u32 Dst(u32 g, u32 tmp, bool load = false, bool pin = true) {
        if (!Fwd())
            return tmp;
        const u32 h = HostReg(g, load);
        if (!recording) {
            dirty[g] = true;
            if (pin)
                pinned |= 1u << g;
        }
        return h;
    }
    void Done(u32 g, u32 reg) {
        if (!Fwd())
            Store(reg, g);
    }
    void StoreNZ(u32 result) {
        CatScope cat(*this, CatFlags);
        const u32 pin_save = pinned;
        const u32 n = Dst(F_N, R0);
        e.RLWINM(n, result, 1, 31, 31);
        Done(F_N, n);
        const u32 z = Dst(F_Z, R0);
        e.CNTLZW(z, result);
        e.SRWI(z, z, 5);
        Done(F_Z, z);
        pinned = pin_save;
    }
    // Carry flag (0/1) -> XER[CA]
    void CarryIn() {
        CatScope cat(*this, CatFlags);
        if (!recording)
            n_carry_in++;
        if (Fwd()) {
            e.ADDIC(R0, HostReg(F_C, true), -1);
            return;
        }
        Load(F_C, R0);
        e.ADDIC(R0, R0, -1);
    }
    // XER[CA] -> dst (0/1)
    void CarryOut(u32 dst) {
        CatScope cat(*this, CatFlags);
        e.LI(dst, 0);
        e.ADDZE(dst, dst);
    }

    /// Branches over the instruction when the condition fails; nullptr for AL.
    u32* CondSkip(u32 cond) {
        CatScope cat(*this, CatCond);
        const auto flag = [this](u32 off) {
            e.LWZ(R0, CPU, off);
            e.CMPWI(0, R0, 0);
        };
        switch (cond) {
        case 0x0: flag(o.z); return e.BC(EQ, true);   // EQ: skip if Z == 0
        case 0x1: flag(o.z); return e.BC(EQ, false);  // NE
        case 0x2: flag(o.c); return e.BC(EQ, true);   // CS
        case 0x3: flag(o.c); return e.BC(EQ, false);  // CC
        case 0x4: flag(o.n); return e.BC(EQ, true);   // MI
        case 0x5: flag(o.n); return e.BC(EQ, false);  // PL
        case 0x6: flag(o.v); return e.BC(EQ, true);   // VS
        case 0x7: flag(o.v); return e.BC(EQ, false);  // VC
        case 0x8:                                     // HI: C && !Z
        case 0x9:                                     // LS
            Load(F_C, R11);
            Load(F_Z, R12);
            e.ANDC(R0, R11, R12, true);
            return e.BC(EQ, cond == 0x8);
        case 0xa: // GE: N == V
        case 0xb: // LT
            Load(F_N, R11);
            Load(F_V, R12);
            e.XOR(R0, R11, R12, true);
            return e.BC(EQ, cond == 0xb);
        case 0xc: // GT: !Z && N == V
        case 0xd: // LE
            Load(F_N, R11);
            Load(F_V, R12);
            e.XOR(R0, R11, R12);
            Load(F_Z, R11);
            e.OR(R0, R0, R11, true);
            return e.BC(EQ, cond == 0xd);
        default:
            return nullptr;
        }
    }

    // --- instructions ---
    Result Branch(u32 inst, u32 pc, u32 cond) {
        const s32 offset = static_cast<s32>(inst << 8) >> 6;
        const u32 target = pc + 8 + static_cast<u32>(offset);
        u32* skip = CondSkip(cond);
        if (Bit(inst, 24)) {
            e.LoadImm(R4, pc + 4);
            Store(R4, 14);
        }
        ExitTo(target);
        if (skip) {
            e.Bind(skip);
            ExitTo(pc + 4);
        }
        return Result::Ended;
    }

    Result BranchExchange(u32 inst, u32 pc, u32 cond) {
        u32* skip = CondSkip(cond);
        Load(Bits(inst, 0, 3), R4);
        if (Bit(inst, 5)) { // BLX: the target is read before LR is written
            e.LoadImm(R5, pc + 4);
            Store(R5, 14);
        }
        e.ANDI_(R5, R4, 1);
        e.STW(R5, CPU, o.t);
        e.RLWINM(R4, R4, 0, 0, 30);
        e.STW(R4, CPU, o.reg[15]);
        ExitIndirect();
        if (skip) {
            e.Bind(skip);
            ExitTo(pc + 4);
        }
        return Result::Ended;
    }

    void Body(u32 inst, u32 pc) {
        if ((inst & 0x0fffffff) == 0x0320f000)
            return; // NOP
        if ((inst & 0x0fff0ff0) == 0x016f0f10) {
            Load(Bits(inst, 0, 3), R4);
            e.CNTLZW(R4, R4);
            StoreReg(R4, Bits(inst, 12, 15));
            return;
        }
        if ((inst & 0x0f8f03f0) == 0x068f0070) {
            Extend(inst);
            return;
        }
        if (IsMultiply(inst)) {
            Multiply(inst);
            return;
        }
        if (Bits(inst, 25, 27) == 6) {
            VfpLoadStore(inst, pc);
            return;
        }
        if (g_vfp_fast && Supported(inst) && VfpBitsSupported(inst)) {
            VfpBits(inst);
            return;
        }
        if (g_vfp_fast && Supported(inst) && VfpFastSupported(inst)) {
            VfpFast(inst);
            return;
        }
        if (g_vfp_cmp && Supported(inst) && VfpCmpSupported(inst)) {
            VfpCmp(inst);
            return;
        }
        if (g_vfp_mla && Supported(inst) && VfpMlaSupported(inst)) {
            VfpMla(inst);
            return;
        }
        if (g_vfp_cvt && Supported(inst) && VfpCvtSupported(inst)) {
            VfpCvt(inst);
            return;
        }
        if (g_vfp_cvt && Supported(inst) && VfpCvtToIntSupported(inst)) {
            VfpCvtToInt(inst);
            return;
        }
        if (g_vfp_move && Supported(inst) && VfpMoveSupported(inst)) {
            VfpMove(inst);
            return;
        }
        if (g_vfp_cdp && VfpCdpSupported(inst)) {
            // dyncom's own VFP routines, called directly (guest core registers untouched)
            e.MR(R3, CPU);
            e.LoadImm(R4, inst);
            e.CallAbs(reinterpret_cast<const void*>(&JitVfpCdp));
            return;
        }
        const u32 op = Bits(inst, 25, 27);
        if (op == 2 || op == 3)
            LoadStore(inst, pc);
        else if (op == 4)
            BlockTransfer(inst, pc);
        else if (ExtraLoadStoreSupported(inst))
            ExtraLoadStore(inst, pc);
        else
            DataProcessing(inst, pc);
    }

    void Extend(u32 inst) {
        const u32 op1 = Bits(inst, 20, 22);
        const u32 rotate = Bits(inst, 10, 11) * 8;
        Load(Bits(inst, 0, 3), R4);
        if (rotate)
            e.ROTRWI(R4, R4, rotate);
        switch (op1) {
        case 2: e.EXTSB(R4, R4); break;              // SXTB
        case 3: e.EXTSH(R4, R4); break;              // SXTH
        case 6: e.RLWINM(R4, R4, 0, 24, 31); break;  // UXTB
        case 7: e.RLWINM(R4, R4, 0, 16, 31); break;  // UXTH
        }
        StoreReg(R4, Bits(inst, 12, 15));
    }

    /// The shifter operand into out, and its carry-out into carry when wanted.
    /// Operand 2 of a data-processing instruction; returns the register holding it (`out`, or
    /// with jitfwd the cached register of an unshifted Rm)
    u32 ShifterOperand(u32 inst, u32 pc, u32 out, bool want_carry, u32 carry) {
        if (Bit(inst, 25)) {
            const u32 imm8 = Bits(inst, 0, 7), rot = Bits(inst, 8, 11) * 2;
            const u32 value = rot ? (imm8 >> rot) | (imm8 << (32 - rot)) : imm8;
            e.LoadImm(out, value);
            if (want_carry) {
                if (rot == 0)
                    Load(F_C, carry);
                else
                    e.LI(carry, value >> 31);
            }
            return out;
        }
        const u32 type = Bits(inst, 5, 6), amount = Bits(inst, 7, 11);
        const u32 src = Src(Bits(inst, 0, 3), pc, R7);
        switch (type) {
        case 0: // LSL
            if (amount == 0) {
                if (want_carry)
                    Load(F_C, carry);
                if (Fwd())
                    return src;
                e.MR(out, src);
            } else {
                if (want_carry)
                    e.RLWINM(carry, src, amount, 31, 31);
                e.SLWI(out, src, amount);
            }
            break;
        case 1: // LSR (#0 means 32)
            if (amount == 0) {
                if (want_carry)
                    e.SRWI(carry, src, 31);
                e.LI(out, 0);
            } else {
                if (want_carry)
                    e.RLWINM(carry, src, (33 - amount) & 31, 31, 31);
                e.SRWI(out, src, amount);
            }
            break;
        case 2: // ASR (#0 means 32)
            if (want_carry) {
                if (amount == 0)
                    e.SRWI(carry, src, 31);
                else
                    e.RLWINM(carry, src, (33 - amount) & 31, 31, 31);
            }
            e.SRAWI(out, src, amount == 0 ? 31 : amount);
            break;
        case 3: // ROR (#0 means RRX)
            if (amount == 0) {
                Load(F_C, R0);
                if (want_carry)
                    e.ANDI_(carry, src, 1);
                e.SRWI(out, src, 1);
                e.RLWIMI(out, R0, 31, 0, 0);
            } else {
                if (want_carry)
                    e.RLWINM(carry, src, (33 - amount) & 31, 31, 31);
                e.ROTRWI(out, src, amount);
            }
            break;
        }
        return out;
    }

    void DataProcessing(u32 inst, u32 pc) {
        const u32 opcode = Bits(inst, 21, 24);
        const bool s = Bit(inst, 20);
        const u32 rn = Bits(inst, 16, 19), rd = Bits(inst, 12, 15);
        const bool logical = opcode == 0 || opcode == 1 || opcode == 8 || opcode == 9 ||
                             opcode >= 12;
        const bool writes_rd = opcode < 8 || opcode > 11;
        const bool uses_rn = opcode != 13 && opcode != 15;
        const u32 pin_save = pinned;
        // r4 = Rn, r5 = operand 2, r6 = shifter carry, r8 = result, r6/r9 = C/V; with jitfwd
        // the cached registers instead, and the result straight into Rd's unless the V flag
        // still needs the operands afterwards
        const bool direct = Fwd() && writes_rd && rd != 15 && !(s && !logical);
        u32 res = R8;
        if (direct) {
            const bool rd_read = (uses_rn && rd == rn) || (!Bit(inst, 25) && rd == Bits(inst, 0, 3));
            res = Dst(rd, R8, rd_read);
        }
        // Logical S: the shifter carry goes straight into C's register
        const u32 carry = logical && s ? Dst(F_C, R6, true) : R6;
        const u32 b = ShifterOperand(inst, pc, (opcode == 13 && Bit(inst, 25)) ? res : R5,
                                     logical && s, carry);
        const u32 a = uses_rn ? Src(rn, pc, R4) : R4;

        switch (opcode) {
        case 0: case 8: e.AND(res, a, b); break;
        case 1: case 9: e.XOR(res, a, b); break;
        case 12: e.OR(res, a, b); break;
        case 13:
            if (res != b)
                e.MR(res, b);
            break;
        case 14: e.ANDC(res, a, b); break;
        case 15: e.NOT(res, b); break;
        case 4: case 11: e.ADDC(res, a, b); break;         // ADD, CMN
        case 5: CarryIn(); e.ADDE(res, a, b); break;       // ADC
        case 2: case 10: e.SUBFC(res, b, a); break;        // SUB, CMP: a - b
        case 6: CarryIn(); e.SUBFE(res, b, a); break;      // SBC: a + ~b + C
        case 3: e.SUBFC(res, a, b); break;                 // RSB: b - a
        case 7: CarryIn(); e.SUBFE(res, a, b); break;      // RSC
        }
        if (s) {
            if (!logical) {
                const u32 c = Dst(F_C, R6);
                CarryOut(c);
                Done(F_C, c);
                // V: additions ((a ^ r) & (b ^ r)), subtractions ((a ^ b) & (a ^ r)), a = minuend
                CatScope cat_v(*this, CatFlags);
                const bool add = opcode == 4 || opcode == 5 || opcode == 11;
                const bool reverse = opcode == 3 || opcode == 7;
                const u32 x = reverse ? b : a, y = reverse ? a : b;
                if (add) {
                    e.XOR(R9, a, res);
                    e.XOR(R10, b, res);
                } else {
                    e.XOR(R9, x, y);
                    e.XOR(R10, x, res);
                }
                e.AND(R9, R9, R10);
                const u32 v = Dst(F_V, R9);
                e.SRWI(v, R9, 31);
                Done(F_V, v);
            } else {
                Done(F_C, carry);
            }
            StoreNZ(res);
        }
        if (writes_rd && !direct)
            StoreReg(res, rd);
        pinned = pin_save;
    }

    // C1 (battery key jitldm): one check for a run of `words` word transfers from MADDR: aligned,
    // inside one page, page mapped -> r6 = host address of the first word. Else the branches in
    // `slow`, bound by the caller to the per-word path (EmitRead/EmitWrite, the same checks per
    // word). Clobbers r0, r6, r7.
    // fmcount (C4 step 1): g_fm_counts[addr >> 17] += words, inline (r6, r7; no CR change; not
    // r0: addi reads it as 0)
    void FmCount(u32 addr, u32 words) {
        if (!g_fmcount)
            return;
        e.LoadImm(R7, static_cast<u32>(reinterpret_cast<std::uintptr_t>(g_fm_counts)));
        e.RLWINM(R6, addr, 32 - 15, 15, 29); // (addr >> 17) * 4
        e.ADD(R7, R7, R6);
        e.LWZ(R6, R7, 0);
        e.ADDI(R6, R6, static_cast<s32>(words));
        e.STW(R6, R7, 0);
    }

    void FastRunCheck(u32 words, std::vector<u32*>& slow) {
        CatScope cat(*this, CatAddr);
        FmCount(MADDR, words);
        if (g_sched_lookup) {
            // jitsched: the page-table load first, the other checks while it is in flight, the
            // pointer tested in cr1 (cr0 holds the alignment / page-span tests)
            e.RLWINM(R6, MADDR, 22, 10, 29);
            e.LWZX(R6, PAGES, R6);
            e.ANDI_(R0, MADDR, 3);
            e.ADDI(R7, MADDR, static_cast<s32>(4 * (words - 1)));
            slow.push_back(e.BC(EQ, false));
            e.XOR(R0, R7, MADDR);
            e.CMPWI(1, R6, 0);
            e.CMPLWI(0, R0, 0x1000);
            slow.push_back(e.BC(EQ, true, 1));
            slow.push_back(e.BC(LT, false));
            e.RLWINM(R7, MADDR, 0, 20, 31);
            e.ADD(R6, R6, R7);
            return;
        }
        e.ANDI_(R0, MADDR, 3);
        slow.push_back(e.BC(EQ, false));
        e.ADDI(R7, MADDR, static_cast<s32>(4 * (words - 1)));
        e.XOR(R0, R7, MADDR);
        e.CMPLWI(0, R0, 0x1000);
        slow.push_back(e.BC(LT, false));
        e.RLWINM(R6, MADDR, 22, 10, 29);
        e.LWZX(R6, PAGES, R6);
        e.CMPWI(0, R6, 0);
        slow.push_back(e.BC(EQ, true));
        e.RLWINM(R7, MADDR, 0, 20, 31);
        e.ADD(R6, R6, R7);
    }

    // Address in r5 -> value in dst (default r8; width 4/2/1, zero-extended); clobbers r0, r3-r12
    // (a dst among the cached registers survives the slow path's call: they are callee-saved)
    // Page-table lookup + alignment check for an access at r5: r6 = page pointer, r7 = offset;
    // branches to the slow path returned in slow1/slow2 (slow2 only for width > 1)
    void LookupChecks(u32 width, u32*& slow1, u32*& slow2) {
        CatScope cat(*this, CatAddr);
        slow2 = nullptr;
        FmCount(R5, 1);
        e.RLWINM(R6, R5, 22, 10, 29);
        e.LWZX(R6, PAGES, R6);
        if (g_sched_lookup) {
            // jitsched: alignment + offset while the page-table load is in flight, pointer in cr1
            if (width > 1)
                e.ANDI_(R0, R5, width - 1);
            e.RLWINM(R7, R5, 0, 20, 31);
            e.CMPWI(1, R6, 0);
            if (width > 1)
                slow2 = e.BC(EQ, false);
            slow1 = e.BC(EQ, true, 1);
            return;
        }
        e.CMPWI(0, R6, 0);
        slow1 = e.BC(EQ, true);
        if (width > 1) {
            e.ANDI_(R0, R5, width - 1);
            slow2 = e.BC(EQ, false);
        }
        e.RLWINM(R7, R5, 0, 20, 31);
    }

    // C4 fastmem (window on): one rlwinm. tests the alignment bits and the two top address bits
    // (rotated into the low bits; the window covers 0-0x3FFFFFFF), r6 = window base (128 KB-aligned:
    // one lis). The access is then base + address; an unmapped block faults (DSI -> slow stub).
    bool FastmemOn(u32 pc) const {
        return Fastmem::g_base != 0 && !g_fmcount && !g_nofast.count(pc) && (recording || SiteRoom(e.Ptr()));
    }
    // Returns the index register for the access. jitfmmask: r0 = address & 0x3FFFFFFF, no branch
    // (misaligned byte-reversed accesses are handled by Espresso, pa22; a page-crossing one into an
    // unmapped block faults like any other -> the slow stub redoes it whole). The slow stub stays
    // reachable through the fault site only.
    u32 FastmemCheck(u32 width, u32*& slow1, u32*& slow2) {
        CatScope cat(*this, CatAddr);
        slow2 = nullptr;
        if (g_fm_mask) {
            e.RLWINM(R0, R5, 0, 2, 31);
            slow1 = nullptr;
        } else {
            e.RLWINM(R0, R5, 2, width == 4 ? 28 : width == 2 ? 29 : 30, 31, true);
            slow1 = e.BC(EQ, false);
        }
        if (!fm_reg)
            e.LoadImm(R6, Fastmem::g_base);
        return g_fm_mask ? R0 : R5;
    }

    // jitfmchk: page-table access for r5 (r6 = page pointer, r7 = offset; clobbers r0, r6, r7, cr0), the
    // same checks as LookupChecks. Branches to to_slow1 (no host pointer) / to_slow2 (misaligned)
    void CheckedAccess(u32 width, bool write, u32 reg, u32*& to_slow1, u32*& to_slow2) {
        CatScope cat(*this, CatAddr);
        e.RLWINM(R6, R5, 22, 10, 29);
        e.LWZX(R6, PAGES, R6);
        e.CMPWI(0, R6, 0);
        to_slow1 = e.BC(EQ, true);
        to_slow2 = nullptr;
        if (width > 1) {
            e.ANDI_(R0, R5, width - 1);
            to_slow2 = e.BC(EQ, false);
        }
        e.RLWINM(R7, R5, 0, 20, 31);
        if (write) {
            if (width == 4)
                e.STWBRX(reg, R6, R7);
            else if (width == 2)
                e.STHBRX(reg, R6, R7);
            else
                e.STBX(reg, R6, R7);
        } else {
            if (width == 4)
                e.LWBRX(reg, R6, R7);
            else if (width == 2)
                e.LHBRX(reg, R6, R7);
            else
                e.LBZX(reg, R6, R7);
        }
    }
    // A fastmem site's stub entry (inline slow paths): registers the site; with jitfmchk a checked
    // access first, returning its branch past the slow path (bind it after the slow path)
    u32* SiteEntry(u32* site, u32 pc, u32 width, bool write, u32 reg) {
        if (!site)
            return nullptr;
        SiteAdd(site, e.Ptr(), pc);
        if (!g_fm_check)
            return nullptr;
        u32 *to_slow1, *to_slow2;
        CheckedAccess(width, write, reg, to_slow1, to_slow2);
        u32* past = e.B();
        e.Bind(to_slow1);
        if (to_slow2)
            e.Bind(to_slow2);
        return past;
    }

    void EmitRead(u32 width, u32 pc, u32 dst = R8) {
        u32 *slow1, *slow2;
        const bool fm = FastmemOn(pc);
        u32 rb = R7;
        if (fm) {
            rb = FastmemCheck(width, slow1, slow2);
        } else {
            LookupChecks(width, slow1, slow2);
        }
        u32* const site = fm && !recording ? e.Ptr() : nullptr;
        const u32 ra = fm && fm_reg ? FMBASE : R6;
        if (width == 4)
            e.LWBRX(dst, ra, rb);
        else if (width == 2)
            e.LHBRX(dst, ra, rb);
        else
            e.LBZX(dst, ra, rb);
        if (Deferrable()) {
            cold.push_back(Cold{{slow1, slow2}, e.Ptr(), pc, width, false, dst, site});
            return;
        }
        u32* done = e.B();
        const u32* slow_from = e.Ptr();
        if (slow1)
            e.Bind(slow1);
        if (slow2)
            e.Bind(slow2);
        u32* const checked_done = SiteEntry(site, pc, width, false, dst);
        SetPC(pc);
        e.MR(R3, CPU);
        e.MR(R4, R5);
        e.CallAbs(width == 4   ? reinterpret_cast<const void*>(&Read32)
                  : width == 2 ? reinterpret_cast<const void*>(&Read16)
                               : reinterpret_cast<const void*>(&Read8));
        e.MR(dst, R3);
        SlowFrom(slow_from);
        e.Bind(done);
        if (checked_done)
            e.Bind(checked_done);
    }

    // Address in r5, value in src (default r8)
    void EmitWrite(u32 width, u32 pc, u32 src = R8) {
        u32 *slow1, *slow2;
        const bool fm = FastmemOn(pc);
        u32 rb = R7;
        if (fm) {
            rb = FastmemCheck(width, slow1, slow2);
        } else {
            LookupChecks(width, slow1, slow2);
        }
        u32* const site = fm && !recording ? e.Ptr() : nullptr;
        const u32 ra = fm && fm_reg ? FMBASE : R6;
        if (width == 4)
            e.STWBRX(src, ra, rb);
        else if (width == 2)
            e.STHBRX(src, ra, rb);
        else
            e.STBX(src, ra, rb);
        if (Deferrable()) {
            cold.push_back(Cold{{slow1, slow2}, e.Ptr(), pc, width, true, src, site});
            return;
        }
        u32* done = e.B();
        const u32* slow_from = e.Ptr();
        if (slow1)
            e.Bind(slow1);
        if (slow2)
            e.Bind(slow2);
        u32* const checked_done = SiteEntry(site, pc, width, true, src);
        SetPC(pc);
        e.MR(R3, CPU);
        e.MR(R4, R5);
        e.MR(R5, src);
        e.CallAbs(width == 4   ? reinterpret_cast<const void*>(&Write32)
                  : width == 2 ? reinterpret_cast<const void*>(&Write16)
                               : reinterpret_cast<const void*>(&Write8));
        SlowFrom(slow_from);
        e.Bind(done);
        if (checked_done)
            e.Bind(checked_done);
    }

    // Base (r4) and offset (r10) -> address in r5, writeback done (dyncom's get_addr)
    void Address(u32 inst, u32 pc, bool have_offset_reg, u32 imm_offset) {
        CatScope cat(*this, CatAddr);
        const bool p = Bit(inst, 24), u = Bit(inst, 23), w = Bit(inst, 21);
        const u32 rn = Bits(inst, 16, 19);
        // Rn = PC reads the word-aligned PC + 8; with jitfwd the base is Rn's cached register and
        // an immediate offset (12 bits) goes into one addi
        u32 base = R4;
        if (rn == 15)
            e.LoadImm(R4, (pc & ~3u) + 8);
        else
            base = Src(rn, pc, R4);
        const bool imm_add = Fwd() && !have_offset_reg;
        if (!have_offset_reg && !imm_add)
            e.LoadImm(R10, imm_offset);
        const auto apply = [&](u32 dst) {
            if (imm_add)
                e.ADDI(dst, base, u ? static_cast<s32>(imm_offset) : -static_cast<s32>(imm_offset));
            else if (u)
                e.ADD(dst, base, R10);
            else
                e.SUBF(dst, R10, base);
        };
        if (p) {
            apply(R5);
            if (w)
                StoreReg(R5, rn);
        } else {
            e.MR(R5, base);
            apply(R9);
            StoreReg(R9, rn);
        }
    }

    // C2a (battery key jitldcount): run-time count of single loads/stores by base register: SP,
    // PC (literal), another register first used as a base in this region, or one used before
    // (a page-pointer reuse candidate); x2 for loads/stores. Clobbers r11, r12.
    u32 base_seen = 0;
    void CountLdSt(u32 inst) {
        const u32 rn = Bits(inst, 16, 19);
        const u32 kind = rn == 13 ? 0 : rn == 15 ? 1 : (base_seen & (1u << rn)) ? 3 : 2;
        base_seen |= 1u << rn;
        if (!g_ldst_count || recording)
            return;
        const u32 k = kind * 2 + (Bit(inst, 20) ? 0 : 1);
        e.LoadImm(R11, static_cast<u32>(reinterpret_cast<std::uintptr_t>(&g_ldst_runs[k])));
        e.LWZ(R12, R11, 0);
        e.ADDI(R12, R12, 1);
        e.STW(R12, R11, 0);
    }

    void LoadStore(u32 inst, u32 pc) {
        const bool reg = Bit(inst, 25), byte = Bit(inst, 22), load = Bit(inst, 20);
        const u32 rd = Bits(inst, 12, 15);
        const u32 pin_save = pinned;
        CountLdSt(inst);
        if (reg) {
            // Scaled register offset (dyncom's LnSWoUB(Scaled*)): no carry out
            const u32 type = Bits(inst, 5, 6), amount = Bits(inst, 7, 11);
            const u32 rm = Bits(inst, 0, 3);
            u32 m = R7;
            if (Fwd() && rm != 15)
                m = Src(rm, pc, R7);
            else
                Load(rm, R7);
            switch (type) {
            case 0: e.SLWI(R10, m, amount); break;
            case 1:
                if (amount == 0)
                    e.LI(R10, 0);
                else
                    e.SRWI(R10, m, amount);
                break;
            case 2: e.SRAWI(R10, m, amount == 0 ? 31 : amount); break;
            case 3:
                if (amount == 0) {
                    Load(F_C, R0);
                    e.SRWI(R10, m, 1);
                    e.RLWIMI(R10, R0, 31, 0, 0);
                } else {
                    e.ROTRWI(R10, m, amount);
                }
                break;
            }
            Address(inst, pc, true, 0);
        } else {
            Address(inst, pc, false, Bits(inst, 0, 11));
        }
        if (load) {
            if (rd != 15 && Fwd()) {
                // Straight into Rd's register (written after Rn's writeback, as before)
                EmitRead(byte ? 1 : 4, pc, Dst(rd, R8));
            } else {
                EmitRead(byte ? 1 : 4, pc);
                if (rd == 15) {
                    e.ANDI_(R4, R8, 1);
                    e.STW(R4, CPU, o.t);
                    e.RLWINM(R8, R8, 0, 0, 30);
                }
                StoreReg(R8, rd);
            }
        } else if (rd != 15 && Fwd()) {
            EmitWrite(byte ? 1 : 4, pc, Src(rd, pc, R8)); // read after writeback, as dyncom does
        } else {
            Load(rd, R8); // read after writeback, as dyncom does
            EmitWrite(byte ? 1 : 4, pc);
        }
        pinned = pin_save;
    }

    void ExtraLoadStore(u32 inst, u32 pc) {
        const bool imm = Bit(inst, 22), load = Bit(inst, 20);
        const u32 sh = Bits(inst, 5, 6), rd = Bits(inst, 12, 15);
        const u32 pin_save = pinned;
        CountLdSt(inst);
        if (imm) {
            Address(inst, pc, false, (Bits(inst, 8, 11) << 4) | Bits(inst, 0, 3));
        } else {
            Load(Bits(inst, 0, 3), R10);
            Address(inst, pc, true, 0);
        }
        if (load) {
            const u32 v = rd != 15 && Fwd() ? Dst(rd, R8) : R8;
            EmitRead(sh == 2 ? 1 : 2, pc, v);
            if (sh == 2)
                e.EXTSB(v, v);
            else if (sh == 3)
                e.EXTSH(v, v);
            if (v == R8)
                StoreReg(R8, rd);
        } else if (rd != 15 && Fwd()) {
            EmitWrite(2, pc, Src(rd, pc, R8));
        } else {
            Load(rd, R8);
            EmitWrite(2, pc);
        }
        pinned = pin_save;
    }

    // LDM/STM (dyncom: address and writeback first, then the transfers)
    void BlockTransfer(u32 inst, u32 pc) {
        const bool p = Bit(inst, 24), u = Bit(inst, 23), w = Bit(inst, 21), load = Bit(inst, 20);
        const u32 rn = Bits(inst, 16, 19), list = Bits(inst, 0, 15);
        const s32 bytes = 4 * static_cast<s32>(__builtin_popcount(list));
        Load(rn, OLDBASE);
        if (u)
            e.ADDI(MADDR, OLDBASE, p ? 4 : 0);
        else
            e.ADDI(MADDR, OLDBASE, p ? -bytes : -bytes + 4);
        if (w) {
            const u32 wb = rn != 15 ? Dst(rn, R4, false, false) : R4;
            e.ADDI(wb, OLDBASE, u ? bytes : -bytes);
            if (wb == R4)
                StoreReg(R4, rn);
        }
        // C1: the whole list in one page -> straight byte-reversed loads/stores. Both paths make
        // the same register-cache operations in the same order, so they end in the same state.
        const bool fast = g_fast_ldm && !recording && bytes >= 8;
        std::vector<u32*> slow;
        u32* done = nullptr;
        CacheState after{};
        if (fast) {
            const CacheState before = SaveCache();
            FastRunCheck(static_cast<u32>(bytes / 4), slow);
            for (u32 i = 0; i < 16; i++) {
                if (!Bit(list, i))
                    continue;
                if (load) {
                    // jitfwd: straight into the register's cached copy (same cache operations as
                    // the slow path below)
                    const u32 v = i != 15 ? Dst(i, R8, false, false) : R8;
                    e.LWBRX(v, R0, R6);
                    if (i == 15) {
                        e.ANDI_(R4, R8, 1);
                        e.STW(R4, CPU, o.t);
                        e.RLWINM(R8, R8, 0, 0, 30);
                    }
                    if (v == R8)
                        StoreReg(R8, i);
                } else {
                    u32 v = R8;
                    if (i == rn)
                        v = Fwd() ? OLDBASE : (e.MR(R8, OLDBASE), R8);
                    else if (Fwd() && i != 15)
                        v = Src(i, pc, R8, false);
                    else
                        Load(i, R8);
                    e.STWBRX(v, R0, R6);
                }
                e.ADDI(R6, R6, 4);
            }
            after = SaveCache();
            done = e.B();
            for (u32* b : slow)
                e.Bind(b);
            RestoreCache(before);
        }
        const u32* slow_from = e.Ptr();
        const bool outer_slow = fast && !in_slow;
        if (outer_slow)
            in_slow = true;
        for (u32 i = 0; i < 16; i++) {
            if (!Bit(list, i))
                continue;
            e.MR(R5, MADDR);
            if (load) {
                const u32 v = i != 15 ? Dst(i, R8, false, false) : R8;
                EmitRead(4, pc, v);
                if (i == 15) {
                    e.ANDI_(R4, R8, 1);
                    e.STW(R4, CPU, o.t);
                    e.RLWINM(R8, R8, 0, 0, 30);
                }
                if (v == R8)
                    StoreReg(R8, i);
            } else {
                u32 v = R8;
                if (i == rn)
                    v = Fwd() ? OLDBASE : (e.MR(R8, OLDBASE), R8);
                else if (Fwd() && i != 15)
                    v = Src(i, pc, R8, false);
                else
                    Load(i, R8);
                EmitWrite(4, pc, v);
            }
            e.ADDI(MADDR, MADDR, 4);
        }
        if (fast) {
            ASSERT_MSG(SaveCache() == after, "JIT: LDM/STM paths left different cache states");
            if (outer_slow) {
                in_slow = false;
                SlowFrom(slow_from);
            }
            e.Bind(done);
        }
    }

    Emitter& e;
    const Offsets& o;
};

#if defined(__WIIU__)
#include "core/arm/dyncom/jit_ppc/tier2.inc"
#endif

} // namespace

std::string Tier2Report() {
#if defined(__WIIU__)
    return Tier2MissReport();
#else
    return {};
#endif
}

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

#if defined(__WIIU__)
// fptest=1: native single-precision results vs dyncom's (JitVfpCdp on S0 = S0 op S1, S2), for
// operands and results that are normal numbers (the native fast paths' condition)
namespace {
float AsF(u32 v) { float f; std::memcpy(&f, &v, 4); return f; }
u32 AsU(float f) { u32 v; std::memcpy(&v, &f, 4); return v; }
bool Normal(u32 v) { const u32 e = (v >> 23) & 0xff; return e != 0 && e != 0xff; }
u32 NativeOp(int k, u32 d, u32 n, u32 m) {
    const float fd = AsF(d), fn = AsF(n), fm = AsF(m);
    float r = 0;
    switch (k) {
    case 0: asm("fmadds %0,%1,%2,%3" : "=f"(r) : "f"(fn), "f"(fm), "f"(fd)); break;  // VMLA  d + n*m
    case 1: asm("fnmsubs %0,%1,%2,%3" : "=f"(r) : "f"(fn), "f"(fm), "f"(fd)); break; // VMLS  d - n*m
    case 2: asm("fnmadds %0,%1,%2,%3" : "=f"(r) : "f"(fn), "f"(fm), "f"(fd)); break; // VNMLA -d - n*m
    case 3: asm("fmsubs %0,%1,%2,%3" : "=f"(r) : "f"(fn), "f"(fm), "f"(fd)); break;  // VNMLS -d + n*m
    case 4: asm("fadds %0,%1,%2" : "=f"(r) : "f"(fn), "f"(fm)); break;
    case 5: asm("fsubs %0,%1,%2" : "=f"(r) : "f"(fn), "f"(fm)); break;
    case 6: asm("fmuls %0,%1,%2" : "=f"(r) : "f"(fn), "f"(fm)); break;
    case 7: asm("fdivs %0,%1,%2" : "=f"(r) : "f"(fn), "f"(fm)); break;
    case 8: { // VMLA as fmuls + fadds (two single roundings)
        float p;
        asm("fmuls %0,%1,%2" : "=f"(p) : "f"(fn), "f"(fm));
        asm("fadds %0,%1,%2" : "=f"(r) : "f"(fd), "f"(p));
        break;
    }
    case 9: { // VMLA in double: exact product, sum rounded to double, then to single
        double p, s;
        asm("fmul %0,%1,%2" : "=f"(p) : "f"(fn), "f"(fm));
        asm("fadd %0,%1,%2" : "=f"(s) : "f"(fd), "f"(p));
        asm("frsp %0,%1" : "=f"(r) : "f"(s));
        break;
    }
    default: { // VMLA as a double fused multiply-add, then rounded to single
        double s;
        asm("fmadd %0,%1,%2,%3" : "=f"(s) : "f"(fn), "f"(fm), "f"(fd));
        asm("frsp %0,%1" : "=f"(r) : "f"(s));
        break;
    }
    }
    return AsU(r);
}
} // namespace

static void RunFpExactTest(ARMul_State& cpu) {
    static const char* const names[] = {"VMLA", "VMLS", "VNMLA", "VNMLS", "VADD", "VSUB", "VMUL", "VDIV",
                                        "VMLA(fmuls+fadds)", "VMLA(double mul+add)", "VMLA(double fmadd)"};
    // VFP data processing on S0 (Sd, accumulator), S1 (Sn), S2 (Sm)
    static const u32 encodings[] = {0xEE000A81u, 0xEE000AC1u, 0xEE100AC1u, 0xEE100A81u,
                                    0xEE300A81u, 0xEE300AC1u, 0xEE200A81u, 0xEE800A81u,
                                    0xEE000A81u, 0xEE000A81u, 0xEE000A81u};
    const auto saved_ext = cpu.ExtReg;
    const u32 saved_fpscr = cpu.VFP[VFP_FPSCR];
    u32 seed = 0x12345678;
    const auto rnd = [&seed] { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
    // operands: exponent 100..154 (products and sums stay normal mostly), random sign and mantissa
    const auto operand = [&rnd] { const u32 r = rnd(); return (r & 0x807fffffu) | ((100u + (rnd() % 55u)) << 23); };
    for (const u32 fpscr : {0u, 0x03000000u}) { // plain; RunFast (FZ, DN)
        for (int k = 0; k < 11; k++) {
            u32 tested = 0, mismatches = 0, skipped = 0;
            std::string first;
            const u32 t0 = Tick();
            for (u32 i = 0; i < 50000; i++) {
                const u32 d = operand(), n = operand(), m = operand();
                const u32 native = NativeOp(k, d, n, m);
                if (!Normal(native)) {
                    skipped++;
                    continue;
                }
                cpu.VFP[VFP_FPSCR] = fpscr;
                cpu.ExtReg[0] = d;
                cpu.ExtReg[1] = n;
                cpu.ExtReg[2] = m;
                JitVfpCdp(&cpu, encodings[k]);
                const u32 dyn = cpu.ExtReg[0];
                tested++;
                if (dyn != native) {
                    if (mismatches++ < 3)
                        first += fmt::format(" d={:08x} n={:08x} m={:08x} dyn={:08x} ppc={:08x}", d, n, m, dyn, native);
                }
            }
            LOG_INFO(Core_ARM11, "FPTEST {} fpscr={:08x} tested={} mismatches={} skipped={} ticks={}{}",
                     names[k], fpscr, tested, mismatches, skipped, Tick() - t0, first);
        }
    }
    // JitVmlaNormal vs dyncom: the four VMLA ops, wide and narrow exponents, near-cancellation
    for (const u32 fpscr : {0u, 0x03000000u}) {
        for (int k = 0; k < 4; k++) {
            u32 tested = 0, mismatches = 0, declined = 0;
            std::string first;
            for (u32 i = 0; i < 200000; i++) {
                const u32 r = rnd();
                const u32 wide = 1u + (rnd() % 254u), narrow = 100u + (rnd() % 55u);
                const u32 n = (rnd() & 0x807fffffu) | (((r & 1) ? wide : narrow) << 23);
                const u32 m = (rnd() & 0x807fffffu) | ((100u + (rnd() % 55u)) << 23);
                u32 d = (rnd() & 0x807fffffu) | ((1u + (rnd() % 254u)) << 23);
                if (r & 2) { // d close to -(n*m) or +(n*m): cancellation in the add
                    const u32 p = AsU(AsF(n) * AsF(m));
                    if (Normal(p))
                        d = (p ^ ((r & 4) ? 0x80000000u : 0u)) + ((rnd() % 5u) - 2u);
                }
                if (!Normal(d))
                    continue;
                cpu.ExtReg[0] = d;
                cpu.ExtReg[1] = n;
                cpu.ExtReg[2] = m;
                cpu.VFP[VFP_FPSCR] = fpscr;
                if (!JitVmlaNormal(&cpu, encodings[k])) {
                    declined++;
                    continue;
                }
                const u32 fast = cpu.ExtReg[0], fast_fpscr = cpu.VFP[VFP_FPSCR];
                cpu.ExtReg[0] = d;
                cpu.VFP[VFP_FPSCR] = fpscr;
                JitVfpCdp(&cpu, encodings[k]);
                tested++;
                if (fast != cpu.ExtReg[0] || fast_fpscr != cpu.VFP[VFP_FPSCR]) {
                    if (mismatches++ < 3)
                        first += fmt::format(" d={:08x} n={:08x} m={:08x} dyn={:08x}/{:08x} fast={:08x}/{:08x}", d, n,
                                             m, cpu.ExtReg[0], cpu.VFP[VFP_FPSCR], fast, fast_fpscr);
                }
            }
            LOG_INFO(Core_ARM11, "FPTEST {}(JitVmlaNormal) fpscr={:08x} tested={} mismatches={} declined={}{}",
                     names[k], fpscr, tested, mismatches, declined, first);
        }
    }
    cpu.ExtReg = saved_ext;
    cpu.VFP[VFP_FPSCR] = saved_fpscr;
}
#endif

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

static std::vector<Jit*> g_jit_list; // jitdup

std::string Jit::DupReport() {
    // guest ARM code lives below 0x01000000 in these games: one bit per instruction word
    constexpr u32 Words = 0x01000000 / 4;
    static std::vector<u64> seen(Words / 64);
    std::fill(seen.begin(), seen.end(), 0);
    u64 regions = 0, total = 0, unique = 0, outside = 0;
    for (Jit* j : g_jit_list)
        for (const Slot& s : j->slots) {
            if (s.state != 1 || s.pc == 0xffffffff)
                continue;
            regions++;
            total += s.n;
            for (u32 i = 0; i < s.n; i++) {
                const u32 w = (s.pc >> 2) + i;
                if (w >= Words) {
                    outside++;
                    continue;
                }
                u64& b = seen[w / 64];
                const u64 m = 1ull << (w % 64);
                if (!(b & m)) {
                    b |= m;
                    unique++;
                }
            }
        }
    return fmt::format("JITDUP regions {} guest instructions compiled {} unique {} (x{:.2f}), avg {:.1f} per region, "
                       "{} above 16 MB",
                       regions, total, unique, unique ? double(total) / double(unique) : 0.0,
                       regions ? double(total) / double(regions) : 0.0, outside);
}

Jit::Jit(ARMul_State& cpu_) : cpu(cpu_), slots(SlotCount) {
    g_jit_list.push_back(this);
    const std::size_t slice_bytes = (CodeMemory::Capacity() / SliceCores) & ~std::size_t{4095};
    code_start = static_cast<u32*>(CodeMemory::Alloc(slice_bytes, "ARM JIT core slice"));
    code_next = code_start;
    code_end = code_start ? code_start + slice_bytes / 4 : nullptr;
    if (code_start)
        SiteRegisterSlice(code_start, code_end);
    if (g_count && code_start && !g_tier2) {
        counts = new CountState;
        for (auto& j : count_jits)
            if (!j) {
                j = this;
                break;
            }
    }
    if (g_code_map && code_start) {
        map_cap = static_cast<u32>(slice_bytes / 512);
        map_instr_cap = static_cast<u32>(slice_bytes / 32);
        map = new MapRegion[map_cap];
        map_instrs = new u32[map_instr_cap];
        if (g_cat_map) {
            map_cat_cap = map_instr_cap;
            map_cats = new u32[map_cat_cap];
        }
        for (auto& j : mapped_jits) {
            if (!j) {
                j = this;
                break;
            }
        }
        if (g_cat_map)
            WiiUPerf::SetJitClassifier(&ClassifyAny, cat_class_names, CatClasses);
        else
            WiiUPerf::SetJitClassifier(&ClassifyAny, class_names, ClsCount);
        LOG_INFO(Core_ARM11, "JIT: code map on ({} regions, {} instructions per flush)", map_cap, map_instr_cap);
        const Offsets o = MakeOffsets(cpu);
        LOG_INFO(Core_ARM11, "JIT: state offsets r0={} r15={} n={} z={} c={} v={} t={} extreg={} fpscr={}",
                 o.reg[0], o.reg[15], o.n, o.z, o.c, o.v, o.t, o.extreg, o.fpscr);
    }
    EmitDispatcher();
    code_empty = code_next;
#if defined(__WIIU__)
    if (g_fptest) {
        static bool done = false; // once per launch (the first core's JIT)
        if (!done) {
            done = true;
            RunFpExactTest(cpu);
        }
    }
#endif
}

// Shared tail of indirect exits (PC already stored): if PC is an ARM-mode region and the
// budget covers it, jump into its body; else return what ran, as every region's epilogue does
void Jit::EmitDispatcher() {
    dispatcher = nullptr;
    Trace("[citra jit] slice %p..%p dispatcher %s", static_cast<void*>(code_start),
          static_cast<void*>(code_end), (g_diag & DiagNoDispatch) ? "off" : "on");
    if (!code_start || (g_diag & DiagNoDispatch))
        return;
#if defined(CITRA_JIT_PPC32)
    static_assert(sizeof(Slot) == 32);
    static const Offsets o = MakeOffsets(cpu);
    CodeMemory::BeginWrite();
    Emitter e(code_next);
    u32* const start = e.Ptr();
    e.LWZ(R5, CPU, o.t);
    e.CMPWI(0, R5, 0);
    u32* to_exit1 = e.BC(EQ, false);
    e.LWZ(R4, CPU, o.reg[15]);
    e.RLWINM(R6, R4, 3, 27 - SlotBits, 26); // ((pc >> 2) & (SlotCount - 1)) * 32
    e.LoadImm(R7, static_cast<u32>(reinterpret_cast<std::uintptr_t>(slots.data())));
    e.ADD(R6, R6, R7);
    e.LWZ(R8, R6, static_cast<s32>(offsetof(Slot, pc)));
    e.CMPLW(0, R8, R4);
    u32* to_exit2 = e.BC(EQ, false);
    e.LBZ(R8, R6, static_cast<s32>(offsetof(Slot, state)));
    e.CMPWI(0, R8, 1);
    u32* to_exit3 = e.BC(EQ, false);
    e.LBZ(R9, R6, static_cast<s32>(offsetof(Slot, n)));
    e.CMPLW(0, BUDGET, R9);
    u32* to_exit4 = e.BC(LT, true);
    e.LWZ(R10, R6, static_cast<s32>(offsetof(Slot, body)));
    if (g_count) { // Bet A item 4: regions entered through the dispatcher's lookup
        e.LoadImm(R11, static_cast<u32>(reinterpret_cast<std::uintptr_t>(&g_disp_count[0])));
        e.LWZ(R12, R11, 0);
        e.ADDI(R12, R12, 1);
        e.STW(R12, R11, 0);
    }
    e.MTCTR(R10);
    e.BCTR();
    for (u32* b : {to_exit1, to_exit2, to_exit3, to_exit4})
        e.Bind(b);
    if (g_count) { // ... and indirect exits it could not link (back to C++)
        e.LoadImm(R11, static_cast<u32>(reinterpret_cast<std::uintptr_t>(&g_disp_count[1])));
        e.LWZ(R12, R11, 0);
        e.ADDI(R12, R12, 1);
        e.STW(R12, R11, 0);
    }
    if (g_bench) // H1 body timing: the exit to C++ through the dispatcher
        BenchStamp(e, 1);
    if (!g_tier2) { // C5: back to C++, as Compiler::Epilogue
        u32 slot = 0;
        for (u32 g = 0; g < 20; g++) {
            if (!((g_fixed >> g) & 1))
                continue;
            const s32 off = g < 16 ? o.reg[g] : g == 16 ? o.n : g == 17 ? o.z : g == 18 ? o.c : o.v;
            e.STW(R14 + slot++, CPU, off);
        }
    }
    e.SUBF(R3, BUDGET, BUDGET0);
    e.LWZ(R0, R1, FrameSize + 4);
    for (u32 r = R14; r <= R31; r++)
        e.LWZ(r, R1, 8 + 4 * static_cast<s32>(r - R14));
    e.MTLR(R0);
    e.ADDI(R1, R1, FrameSize);
    e.BLR();
    CodeMemory::EndWrite(start, e.Size());
    dispatcher = start;
    dispatcher_end = e.Ptr();
    code_next = e.Ptr();
#endif
}

bool count_windowed = false; // CountReportWindow has reported (the exit report is skipped)
int g_bench = 0;
bool g_bench_stamp = false; // H1: time-base stamps at body entry and at the exits to C++
u32 g_bench_ts[2] = {};
volatile int g_bench_phase = 0;
bool g_bench_done = false;
namespace {
struct BenchSnap {
    std::array<u32, 16> reg;
    u32 cpsr, n, z, c, v, iff, t; // (exclusive monitor: LDREX/STREX leave generated code: skipped)
    std::array<u32, VFP_SYSTEM_REGISTER_COUNT> vfp;
    std::array<u32, 64> ext;
};
void SnapGet(BenchSnap& s, const ARMul_State* c) {
    s.reg = c->Reg;
    s.cpsr = c->Cpsr, s.n = c->NFlag, s.z = c->ZFlag, s.c = c->CFlag, s.v = c->VFlag;
    s.iff = c->IFFlags, s.t = c->TFlag;
    s.vfp = c->VFP;
    s.ext = c->ExtReg;
}
void SnapPut(const BenchSnap& s, ARMul_State* c) {
    c->Reg = s.reg;
    c->Cpsr = s.cpsr, c->NFlag = s.n, c->ZFlag = s.z, c->CFlag = s.c, c->VFlag = s.v;
    c->IFFlags = s.iff, c->TFlag = s.t;
    c->VFP = s.vfp;
    c->ExtReg = s.ext;
}
struct BenchTarget {
    u32 pc;
    u64 ppc; // executed PPC in the selection window
    bool have = false;
    BenchSnap snap{};
    u64 game_ticks = 0, game_runs = 0;
};
std::vector<BenchTarget> bench_targets;
std::unordered_map<u32, u32> bench_index;
int bench_window = 0;
u64 bench_calls = 0, bench_hits = 0;
u32 bench_last_pc = 0;
s64 bench_t0 = 0; // OSGetSystemTime (mftb is not usable for this in Cemu)
u32 Median(std::vector<u32>& v) {
    if (v.empty())
        return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}
void BenchSelect() {
    std::unordered_map<u32, u64> by_pc;
    u64 total = 0;
    for (const auto& f : count_totals.folded) {
        by_pc[f.pc] += f.entries * f.words;
        total += f.entries * f.words;
    }
    std::vector<std::pair<u64, u32>> v;
    for (const auto& [pc, p] : by_pc)
        v.emplace_back(p, pc);
    std::sort(v.rbegin(), v.rend());
    u64 covered = 0;
    for (std::size_t k = 0; k < v.size() && bench_targets.size() < 48; k++) {
        bench_index[v[k].second] = static_cast<u32>(bench_targets.size());
        bench_targets.push_back({v[k].second, v[k].first});
        covered += v[k].first;
    }
    LOG_INFO(Core_ARM11, "BENCH {} regions chosen, {:.1f}% of the window's executed PPC; capturing for 3 s",
             bench_targets.size(), total ? 100.0 * covered / total : 0.0);
#if defined(CITRA_JIT_PPC32)
    bench_t0 = OSGetSystemTime();
#endif
    g_bench_phase = 1;
}
} // namespace

void BenchBefore(ARMul_State* cpu) {
    const auto it = bench_index.find(cpu->Reg[15]);
    if (it != bench_index.end() && !bench_targets[it->second].have) {
        SnapGet(bench_targets[it->second].snap, cpu);
        bench_targets[it->second].have = true;
    }
}

namespace {
// H1 variants (key jitbenchvar, e.g. "c5-7e001,cold-0,sb-1"): code-generation switches applied before
// the targets are recompiled; "base" (the defaults) is always first
struct BenchSwitches {
    u32 fixed;
    bool cold, sb, ldm, cb, fwd;
};
BenchSwitches BenchGet() {
    return {g_fixed, g_cold, g_superblock, g_fast_ldm, g_cached_branch, g_fwd};
}
void BenchSet(const BenchSwitches& v) {
    g_fixed = v.fixed, g_cold = v.cold, g_superblock = v.sb, g_fast_ldm = v.ldm, g_cached_branch = v.cb,
    g_fwd = v.fwd;
}
bool BenchParse(const std::string& item, BenchSwitches& v) {
    const auto dash = item.find('-');
    if (dash == std::string::npos)
        return false;
    const std::string k = item.substr(0, dash), val = item.substr(dash + 1);
    const u32 n = static_cast<u32>(std::strtoul(val.c_str(), nullptr, k == "c5" ? 16 : 10));
    if (k == "c5")
        v.fixed = n & 0xFFFFF;
    else if (k == "cold")
        v.cold = n;
    else if (k == "sb")
        v.sb = n;
    else if (k == "ldm")
        v.ldm = n;
    else if (k == "cb")
        v.cb = n;
    else if (k == "fwd")
        v.fwd = n;
    else
        return false;
    return true;
}
} // namespace
std::string g_bench_var;

void BenchRun(ARMul_State* cpu) {
    Jit* j = cpu->jit;
    BenchSnap real;
    SnapGet(real, cpu);
    std::unique_ptr<u8[]> thrash(new u8[4u << 20]);
    static u8 l1buf[64 << 10] __attribute__((aligned(32)));
    auto read_buf = [](const u8* b, u32 size) {
        u32 a = 0;
        for (u32 q = 0; q < size; q += 32)
            a += *reinterpret_cast<const volatile u32*>(b + q);
        return a;
    };
    LOG_INFO(Core_ARM11, "BENCH capture: {} region calls, {} on targets; last pc {:08x}, first target {:08x}", bench_calls,
             bench_hits, bench_last_pc, bench_targets.empty() ? 0u : bench_targets[0].pc);
    const BenchSwitches defaults = BenchGet();
    // "game": the code the game ran, timed whole (C++ entry and exit included); "base" and the
    // variants: recompiled with stamps, only the body (from the body entry to the exit) timed, as
    // when regions link to each other in the game
    std::vector<std::pair<std::string, BenchSwitches>> variants{{"game", defaults}, {"base", defaults}};
    for (std::size_t p = 0; p <= g_bench_var.size();) {
        std::size_t q = g_bench_var.find(',', p);
        if (q == std::string::npos)
            q = g_bench_var.size();
        const std::string item = g_bench_var.substr(p, q - p);
        BenchSwitches v = defaults;
        if (!item.empty() && BenchParse(item, v))
            variants.emplace_back(item, v);
        p = q + 1;
    }
    std::vector<bool> usable(bench_targets.size(), true); // decided by the base variant's trial
    u64 base_l1 = 0, base_warm = 0;
    for (std::size_t vi = 0; vi < variants.size(); vi++) {
        const auto& [vname, sw] = variants[vi];
        BenchSet(sw);
        g_bench_stamp = vi > 0;
        if (vi > 0) { // recompile the targets with this variant (base: the code the game ran)
            j->Flush();
            for (const auto& t : bench_targets) {
                if (!t.have)
                    continue;
                Jit::Slot& sl = j->slots[(t.pc >> 2) & (Jit::SlotCount - 1)];
                sl = Jit::Slot{};
                sl.pc = t.pc;
                j->Compile(sl);
            }
        }
        u64 game = 0, warm = 0, l1i = 0, l1d = 0, l1 = 0, cold = 0, runs = 0, instrs = 0, code_bytes = 0;
        unsigned done = 0, skipped = 0, missing = 0, no_slot = 0, no_end = 0;
        std::string line = "BENCHR " + vname;
        for (std::size_t ti = 0; ti < bench_targets.size(); ti++) {
            auto& t = bench_targets[ti];
            if (!t.have || !t.game_runs || !usable[ti]) {
                missing++;
                continue;
            }
            // the compiled slot, without Lookup's hit counting
            Jit::Slot& slot = j->slots[(t.pc >> 2) & (Jit::SlotCount - 1)];
            if (vi == 0 && !(slot.pc == t.pc && slot.state == 1 && slot.code)) {
                // evicted by a colliding PC since the capture: compile it again (same switches)
                slot = Jit::Slot{};
                slot.pc = t.pc;
                j->Compile(slot);
            }
            const Jit::Slot* s = slot.pc == t.pc && slot.state == 1 && slot.code ? &slot : nullptr;
            const u32* end = nullptr;
            if (s && j->counts) {
                const u32* code0 = reinterpret_cast<const u32*>(s->code);
                for (const auto& r : j->counts->regions) // the record whose body follows this prologue
                    if (r.pc == t.pc && r.body >= code0 && r.body < code0 + 256 && r.end > r.body)
                        end = r.end;
            }
            if (!s || !end) {
                (s ? no_end : no_slot)++;
                if (vi == 0)
                    usable[ti] = false;
                continue;
            }
            const u8* code = reinterpret_cast<const u8*>(s->code);
            const u32 bytes = static_cast<u32>(reinterpret_cast<const u8*>(end) - code);
            // trial: a replay that leaves generated code (slow paths, dyncom hand-backs) could change
            // the machine (GPU / DSP / MMIO): skipped
            u64 one0 = 0, one1 = 0;
            for (u64 x : g_stats.one_calls)
                one0 += x;
            const u64 slow0 = g_stats.slow_calls;
            SnapPut(t.snap, cpu);
            const u32 ran = s->code(cpu, s->n);
            for (u64 x : g_stats.one_calls)
                one1 += x;
            if (!ran || g_stats.slow_calls != slow0 || one1 != one0) {
                skipped++;
                if (vi == 0)
                    usable[ti] = false;
                continue;
            }
            auto run = [&]() {
                SnapPut(t.snap, cpu);
                const u32 t0 = Tick();
                s->code(cpu, s->n);
                const u32 t1 = Tick();
                return vi > 0 ? g_bench_ts[1] - g_bench_ts[0] : t1 - t0;
            };
            auto icbi = [&]() {
#if defined(CITRA_JIT_PPC32)
                for (u32 q = 0; q < bytes; q += 32)
                    asm volatile("icbi 0,%0" : : "r"(code + q) : "memory");
                asm volatile("sync\n\tisync" : : : "memory");
#endif
            };
            std::vector<u32> w, li, ld, lb, cd;
            for (int r = 0; r < 300; r++)
                w.push_back(run());
            for (int r = 0; r < 30; r++) {
                icbi();
                li.push_back(run());
                read_buf(l1buf, sizeof l1buf);
                ld.push_back(run());
                read_buf(l1buf, sizeof l1buf);
                icbi();
                lb.push_back(run());
                if (vi == 0 && r < 8) { // a 4 MB read costs ~25 ms (base only)
                    read_buf(thrash.get(), 4u << 20);
                    cd.push_back(run());
                }
            }
            // cycles = timebase ticks x 20 (Espresso core clock / timebase)
            const double g = 20.0 * t.game_ticks / t.game_runs;
            const u32 mw = Median(w) * 20, mi = Median(li) * 20, md = Median(ld) * 20, mb = Median(lb) * 20,
                      mc = Median(cd) * 20;
            game += t.game_ticks * 20;
            warm += u64{mw} * t.game_runs, l1i += u64{mi} * t.game_runs, l1d += u64{md} * t.game_runs;
            l1 += u64{mb} * t.game_runs, cold += u64{mc} * t.game_runs;
            runs += t.game_runs, instrs += u64{ran} * t.game_runs, code_bytes += bytes;
            done++;
            line += fmt::format(" {:08x}:{}:{}:{:.0f}:{}:{}:{}:{}:{}", t.pc, ran, bytes, g, mw, mi, md, mb, mc);
            if (line.size() > 200) {
                LOG_INFO(Core_ARM11, "{}", line);
                line = "BENCHR " + vname;
            }
        }
        if (line.size() > 8 + vname.size())
            LOG_INFO(Core_ARM11, "{}", line);
        auto pct = [&](u64 x) { return game ? 100.0 * x / game : 0.0; };
        if (vi == 0) {
            LOG_INFO(Core_ARM11,
                     "BENCHSUM game (whole runs): {} regions timed, {} skipped (left generated code), {} not captured, {} not "
                     "compiled, {} without a count record; {} KB of their code; per region run: in game {:.0f} cycles, "
                     "{:.1f} per ARM instruction; replayed alone, as % of in-game time: warm {:.0f}%, L1-I emptied "
                     "{:.0f}%, L1-D emptied {:.0f}%, both L1 emptied {:.0f}%, cold (4 MB read) {:.0f}%",
                     done, skipped, missing, no_slot, no_end, code_bytes >> 10, runs ? double(game) / runs : 0.0,
                     instrs ? double(game) / instrs : 0.0, pct(warm), pct(l1i), pct(l1d), pct(l1), pct(cold));
        } else if (vi == 1) {
            base_l1 = l1, base_warm = warm;
            LOG_INFO(Core_ARM11,
                     "BENCHSUM base (body only): {} regions timed (lost: {} left code, {} not compiled, {} no record), {} KB of their code; per region run warm "
                     "{:.0f} cycles, L1-I emptied {:.0f}, L1-D emptied {:.0f}, both L1 emptied {:.0f} (in game, whole: "
                     "{:.0f})",
                     done, skipped, no_slot, no_end, code_bytes >> 10, runs ? double(warm) / runs : 0.0,
                     runs ? double(l1i) / runs : 0.0, runs ? double(l1d) / runs : 0.0, runs ? double(l1) / runs : 0.0,
                     runs ? double(game) / runs : 0.0);
        } else {
            LOG_INFO(Core_ARM11,
                     "BENCHSUM {}: {} regions timed (lost: {} left code, {} not compiled, {} no record), {} KB of their code; as % of in-game time: warm {:.0f}%, "
                     "L1-I emptied {:.0f}%, L1-D emptied {:.0f}%, both L1 emptied {:.0f}%; against base: warm "
                     "{:+.1f}%, both L1 emptied {:+.1f}%",
                     vname, done, skipped, no_slot, no_end, code_bytes >> 10, pct(warm), pct(l1i), pct(l1d),
                     pct(l1), base_warm ? 100.0 * (double(warm) / base_warm - 1) : 0.0,
                     base_l1 ? 100.0 * (double(l1) / base_l1 - 1) : 0.0);
        }
#if defined(CITRA_JIT_PPC32)
        OSSleepTicks(OSMillisecondsToTicks(20)); // let the log drain
#endif
    }
    BenchSet(defaults);
    SnapPut(real, cpu);
    g_bench_stamp = false;
    g_bench_done = true;
}

void BenchAfter(ARMul_State* cpu, u32 pc, u32 ran, u32 ticks) {
    const auto it = bench_index.find(pc);
    bench_calls++;
    bench_last_pc = pc;
    if (it != bench_index.end())
        bench_hits++;
    if (it != bench_index.end() && ran) {
        bench_targets[it->second].game_ticks += ticks;
        bench_targets[it->second].game_runs++;
    }
#if defined(CITRA_JIT_PPC32)
    if (OSGetSystemTime() - bench_t0 > static_cast<s64>(OSSecondsToTicks(3))) {
#else
    if (true) {
#endif
        g_bench_phase = 0;
        BenchRun(cpu);
    }
}

namespace {
// pa3: guest function starts = BL / BLX targets seen while compiling (the profile groups samples by
// the nearest start at or below the pc); compile and report run on different threads
std::mutex func_mutex;
std::set<u32> func_starts;
u32 GuestFuncOf(u32 pc) {
    std::scoped_lock lock{func_mutex};
    auto it = func_starts.upper_bound(pc);
    return it == func_starts.begin() ? 0 : *std::prev(it);
}
} // namespace
void NoteCallTargets(Memory::MemorySystem& memory, u32 pc, u32 n) {
    static bool registered = false;
    if (!registered) {
        WiiUPerf::SetGuestFuncOf(&GuestFuncOf);
        registered = true;
    }
    std::scoped_lock lock{func_mutex};
    for (u32 i = 0; i < n; i++) {
        const u32 at = pc + 4 * i, inst = memory.Read32(at);
        const s32 off = static_cast<s32>(inst << 8) >> 6; // simm24 << 2
        if ((inst >> 28) != 0xF && (inst & 0x0F000000) == 0x0B000000) // BL
            func_starts.insert(at + 8 + static_cast<u32>(off));
        else if ((inst & 0xFE000000) == 0xFA000000) // BLX imm (to Thumb)
            func_starts.insert((at + 8 + static_cast<u32>(off) + ((inst >> 23) & 2)) | 1);
    }
}

void CountReportWindow() {
    bool any = false;
    for (Jit* j : count_jits)
        if (j && j->counts) {
            j->CountFold(true);
            any = true;
        }
    if (!any)
        return;
    count_windowed = true;
    { // footprint: distinct region code executed in this window
        std::vector<std::pair<u64, u32>> w; // (PPC executed, region bytes)
        u64 all = 0, b_all = 0, b10 = 0, b100 = 0, ppc = 0;
        for (const auto& f : count_totals.folded) {
            all++;
            b_all += f.bytes;
            if (f.entries >= 10)
                b10 += f.bytes;
            if (f.entries >= 100)
                b100 += f.bytes;
            w.emplace_back(f.entries * f.words, f.bytes);
            ppc += f.entries * f.words;
        }
        std::sort(w.rbegin(), w.rend());
        u64 acc = 0, bytes = 0, b50 = 0, b90 = 0, b99 = 0;
        for (const auto& [p, b] : w) {
            acc += p;
            bytes += b;
            if (!b50 && acc * 2 >= ppc)
                b50 = bytes;
            if (!b90 && acc * 10 >= ppc * 9)
                b90 = bytes;
            if (!b99 && acc * 100 >= ppc * 99)
                b99 = bytes;
        }
        LOG_INFO(Core_ARM11,
                 "JITFOOT window: {} regions run, {} KB of their code ({} KB in regions run >= 10x, {} KB "
                 ">= 100x); the hottest code holding 50% of executed PPC: {} KB, 90%: {} KB, 99%: {} KB",
                 all, b_all >> 10, b10 >> 10, b100 >> 10, b50 >> 10, b90 >> 10, b99 >> 10);
    }
    { // Bet A item 4: how region runs began in this window
        const u64 from_cpp = g_stats.runs; // (reset with the stats window, same 5 s cadence)
        const u64 entries = count_totals.entries, disp = g_disp_count[0];
        LOG_INFO(Core_ARM11,
                 "JITCOUNT region entries {}: from C++ {:.1f}%, via the dispatcher lookup {:.1f}%, linked "
                 "directly {:.1f}%; indirect exits back to C++ {}",
                 entries, entries ? 100.0 * from_cpp / entries : 0.0, entries ? 100.0 * disp / entries : 0.0,
                 entries ? 100.0 * (double(entries) - from_cpp - disp) / entries : 0.0, g_disp_count[1]);
        g_disp_count[0] = g_disp_count[1] = 0;
    }
    if (g_bench && ++bench_window == g_bench && !g_bench_phase && !g_bench_done)
        BenchSelect();
    CountReport();
    count_totals = CountTotals{};
    for (int f = 0; f < 4; f++)
        flag_set_total[f] = flag_dead_in_total[f] = flag_dead_out_total[f] = 0;
    for (auto& v : vfp_total)
        v = 0;
    for (auto& v : vfp_runs_total)
        v = 0;
    for (auto& v : vfp_kind_total)
        v = 0;
}

Jit::~Jit() {
    std::erase(g_jit_list, this);
    if (counts) {
        // the 5 s window reports already have it: the big exit report coincided with exit hangs
        if (!count_windowed) {
            CountFold();
            CountReport();
        }
        delete counts;
        for (auto& j : count_jits)
            if (j == this)
                j = nullptr;
    }
    for (auto& j : mapped_jits)
        if (j == this)
            j = nullptr;
    map_count = 0;
    delete[] map;
    delete[] map_instrs;
    CodeMemory::Free(code_start);
}

// Sampler (interrupt context): where host_pc lies in this core's code, if it does
bool Jit::Classify(u32 host_pc, int& kind, int& cls, u32& guest) const {
    const u32* const p = reinterpret_cast<const u32*>(static_cast<std::uintptr_t>(host_pc));
    if (!map || p < code_start || p >= code_end || (host_pc & 3))
        return false;
    cls = -1;
    guest = 0;
    if (dispatcher && p >= dispatcher && p < dispatcher_end) {
        kind = WiiUPerf::JitDispatcher;
        return true;
    }
    const u32 count = map_count;
    u32 lo = 0, hi = count; // the last region starting at or before p
    while (lo < hi) {
        const u32 mid = (lo + hi) / 2;
        if (map[mid].code <= p)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == 0 || p >= map[lo - 1].end) {
        kind = WiiUPerf::JitArea;
        return true;
    }
    const MapRegion& r = map[lo - 1];
    guest = r.guest;
    if (p < r.body) {
        kind = WiiUPerf::JitEntry;
    } else if (p >= r.tail) {
        kind = WiiUPerf::JitExit;
    } else if (!r.n) {
        kind = WiiUPerf::JitTier2;
    } else {
        const u32 off = static_cast<u32>(p - r.body);
        u32 i = 0;
        while (i + 1 < r.n && (map_instrs[r.first + i + 1] >> 8) <= off)
            i++;
        kind = WiiUPerf::JitBody;
        cls = static_cast<int>(map_instrs[r.first + i] & 0xFF);
        guest = r.guest + 4 * i;
        if (map_cats) {
            const u32 at = static_cast<u32>(p - r.code);
            u32 cat = 0; // CatWork until the first mark
            for (u32 k = 0; k < r.cat_n && (map_cats[r.cat_first + k] >> 8) <= at; k++)
                cat = map_cats[r.cat_first + k] & 0xFF;
            // Guest-state loads/stores (base register CPU) apart: in work = first-use loads and spills,
            // in exits = write-back
            const u32 w = *p, op = w >> 26;
            const bool state = ((w >> 16) & 31) == CPU &&
                               (op == 32 || op == 36 || op == 34 || op == 38 || op == 40 || op == 44 ||
                                op == 48 || op == 50 || op == 52 || op == 54);
            cls = static_cast<int>(cat);
            if (state)
                cls = cat == 2 ? CatClasses - 1 : CatClasses - 2;
        }
    }
    return true;
}

void Jit::Link(u32* stub, const Slot& target) {
    // The unlinked stub starts with "b <PC store + return>" (stub + 3); short budget goes there
    if ((stub[0] >> 26) != 18)
        return; // already linked
    const s32 disp = static_cast<s32>(stub[0] << 6) >> 6 & ~3;
    u32* const exit = stub + disp / 4;
    if (exit - (stub + 1) >= 8192 || exit - (stub + 1) < -8192)
        return; // out of bc range: stays unlinked (correct, slower)
    CodeMemory::BeginWrite();
    Emitter p(stub);
    p.CMPLWI(0, BUDGET, target.n);
    Emitter::Bind(p.BC(LT, true), exit);
    Emitter::Bind(p.B(), target.body);
    CodeMemory::EndWrite(stub, 12);
    g_stats.links++;
}

u32 NoFastCount() {
    return static_cast<u32>(g_nofast.size());
}

void Jit::FastmemRecompile() {
    // Patch the queued hot sites in this JIT's slice (each JIT runs this per epoch; entries of
    // the other slice wait for its JIT). No flush: the rest of the code stays.
    fm_epoch_seen = g_fm_epoch;
    const u32 lo = static_cast<u32>(reinterpret_cast<std::uintptr_t>(code_start));
    const u32 hi = static_cast<u32>(reinterpret_cast<std::uintptr_t>(code_end));
    bool writing = false;
    u32 kept = 0;
    for (u32 i = 0; i < g_nofast_queued; i++) {
        HotSite& h = g_nofast_queue[i];
        if (h.site < lo || h.site >= hi) {
            g_nofast_queue[kept++] = h;
            continue;
        }
        if (!writing) {
            CodeMemory::BeginWrite();
            writing = true;
        }
        u32* const at = reinterpret_cast<u32*>(static_cast<std::uintptr_t>(h.site));
        const s32 off = static_cast<s32>(h.stub - h.site);
        *at = 0x48000000u | (static_cast<u32>(off) & 0x03FFFFFCu); // b stub
        CodeMemory::EndWrite(at, 4);
        writing = false;
        g_nofast.insert(h.pc);
        g_fm_flushes++; // (now: sites patched)
    }
    g_nofast_queued = kept;
}

void Jit::Flush() {
#if defined(__WIIU__)
    // The code area may only be written from the codegen core: elsewhere, leave it to the
    // emulation thread (RunPendingFlush before its next run)
    if (OSGetCoreId() != OSGetCodegenCore()) {
        flush_pending = true;
        return;
    }
#endif
    flush_pending = false;
    if (code_next == code_empty && pending.empty() && !g_fmcount) {
        // nothing compiled since the last flush: the slots hold only counters and
        // not-compilable marks, no code to drop (8 MB of slots not refilled)
        g_stats.flush_skips++;
        return;
    }
    CountFold(); // before the code is reused
    map_count = 0; // before the code is reused
    map_instr_next = 0;
    map_cat_next = 0;
    pending.clear();
    std::fill(slots.begin(), slots.end(), Slot{});
    SiteClear(code_start); // this JIT's fastmem sites point into the code being dropped
    code_next = code_start;
    EmitDispatcher();
    code_empty = code_next;
    g_stats.flushes++;
}

const Jit::Slot* Jit::Compile(Slot& slot) {
    struct CompileTimer {
#if defined(__WIIU__)
        // OS system time (64-bit, same 62.15625 MHz): Cemu's mftb gave nonsense here
        const OSTime t0 = OSGetSystemTime();
        ~CompileTimer() {
            g_stats.compile_calls++;
            const OSTime dt = OSGetSystemTime() - t0;
            if (dt > 0 && dt < 0x40000000)
                g_stats.compile_ticks += static_cast<u64>(dt);
        }
#endif
    } compile_timer;
#if defined(__WIIU__)
    if (g_vfp_relaxed) {
        // vfprelaxed: the host FPU flushes denormals (FPSCR[NI]) when the guest's FPSCR.FZ is set
        // (RunFast), as ARM's flush-to-zero; checked on every compile (this thread runs the code)
        const u32 fpscr = cpu.VFP[VFP_FPSCR];
        static u32 logged = ~0u;
        if (fpscr != logged && logged == ~0u) {
            logged = fpscr;
            LOG_INFO(Core_ARM11, "vfprelaxed: guest FPSCR {:08x} (FZ {} DN {}), host NI {}", fpscr,
                     (fpscr >> 24) & 1, (fpscr >> 25) & 1, g_vfp_relaxed_ni ? "follows FZ" : "off");
        }
        if (g_vfp_relaxed_ni) {
            if (fpscr & (1u << 24))
                asm volatile("mtfsb1 29");
            else
                asm volatile("mtfsb0 29");
        }
    }
#endif
    if (!code_start || cpu.TFlag || cpu.InBigEndianMode()) {
        slot.state = 2;
        return nullptr;
    }
    if (static_cast<std::size_t>(code_end - code_next) < MaxRegionInstrs * InstrReserveWords) {
        const u32 pc = slot.pc;
        Flush();
        slots[(pc >> 2) & (SlotCount - 1)].pc = pc;
        return nullptr;
    }
    static const Offsets offsets = MakeOffsets(cpu);
    const auto pages = static_cast<u32>(reinterpret_cast<std::uintptr_t>(
        cpu.memory.GetCurrentPageTable()->GetPointerArray().data()));

    CodeMemory::BeginWrite();
    Emitter e(code_next);
    Compiler compiler(e, offsets);
    compiler.dispatcher = dispatcher;
    compiler.count_state = counts;
    compiler.Prologue(pages);
    u32* const body = e.Ptr();
    e.ADDI(BUDGET, BUDGET, 0); // -n, patched below
    // I1/I2: this region's run counter (r11/r12 are free at a body entry)
    CountRegion count_region{};
    u32 count_id = ~0u;
    if (counts && counts->regions.size() < CountState::Max) {
        count_id = static_cast<u32>(counts->regions.size());
        counts->table[count_id] = 0;
        e.LoadImm(R11, static_cast<u32>(reinterpret_cast<std::uintptr_t>(&counts->table[count_id])));
        e.LWZ(R12, R11, 0);
        e.ADDI(R12, R12, 1);
        e.STW(R12, R11, 0);
    }
    if (g_bench_stamp)
        BenchStamp(e, 0);
    const u32* const counted_from = e.Ptr();
    u32 pc = slot.pc;
    u32 n = 0;
    bool ended = false;
    u8 end_kind = EndCap;
    bool built_by_tier2 = false;
    // Code map: each instruction's first word (from the body) and class, while there is room
    const bool mapping = map && map_count < map_cap && map_instr_next + MaxRegionInstrs <= map_instr_cap;
    u32* const map_out = mapping ? map_instrs + map_instr_next : nullptr;
#if defined(__WIIU__)
    if (g_tier2) {
        n = Tier2Compile(cpu, compiler, e, offsets, slot.pc, MaxRegionInstrs);
        if (n) {
            ended = true; // the block's terminal (and any condition-failed path) exited already
            built_by_tier2 = true;
            g_stats.tier2++;
            g_stats.tier2_instrs += n;
        } else {
            // not supported: start over at the body with tier 1. Rewind, never a new Emitter:
            // EndWrite flushes [code_next, code_next + e.Size()), and a new Emitter would count
            // from the body, leaving the region's tail stale in the instruction cache (console
            // freeze in p25; Cemu has no caches)
            e.Rewind(body + 1);
            compiler.Forget();
            compiler.pinned = 0;
            compiler.links.clear();
            compiler.to_epilogue.clear();
            compiler.cold.clear();
        }
    }
#endif
    if (g_hoist && !built_by_tier2 && compiler.caching) {
        // Bet A spike: guest registers this region reads before writing, in first-use order, from
        // a plain decode of its straight-line ARM instructions (an extra or missed register only
        // changes where the load sits: the cache stays exact either way)
        u8 order[16];
        u32 count = 0;
        u32 seen = 1u << 15, written = 0;
        const auto read = [&](u32 r) {
            if (!((seen | written) >> r & 1)) {
                seen |= 1u << r;
                order[count++] = static_cast<u8>(r);
            }
        };
        u32 scan = slot.pc;
        for (u32 k = 0; k < MaxRegionInstrs; k++, scan += 4) {
            const u32 i = cpu.memory.Read32(scan);
            if ((i >> 28) == 0xF)
                break;
            const bool always = (i >> 28) == 0xE;
            const u32 rn = (i >> 16) & 15, rd = (i >> 12) & 15, rs = (i >> 8) & 15, rm = i & 15;
            const u32 top = (i >> 25) & 7;
            if ((i & 0x0FFFFFF0) == 0x012FFF10) { // BX / BLX register
                read(rm);
                break;
            }
            if (top == 5) // B / BL
                break;
            if (top <= 1 && (i & 0x0E000090) == 0x00000090 && ((i >> 5) & 3) == 0 && top == 0) {
                // multiply family: Rm, Rs, accumulator (bits 12-15); result in bits 16-19
                read(rm), read(rs), read(rd);
                if (always)
                    written |= 1u << rn;
            } else if (top <= 1) { // data processing (immediate or register operand)
                const u32 op = (i >> 21) & 15;
                if (op != 13 && op != 15)
                    read(rn);
                if (top == 0) {
                    read(rm);
                    if (i & 0x10)
                        read(rs);
                }
                if (rd == 15 && !(op >= 8 && op <= 11))
                    break;
                if (always && !(op >= 8 && op <= 11))
                    written |= 1u << rd;
            } else if (top == 2 || top == 3) { // load / store single
                read(rn);
                if (top == 3)
                    read(rm);
                if (!(i & (1u << 20)))
                    read(rd);
                else if (rd == 15)
                    break;
                else if (always)
                    written |= 1u << rd;
            } else if (top == 4) { // LDM / STM
                read(rn);
                if (!(i & (1u << 20)))
                    for (u32 r = 0; r < 15; r++)
                        if (i >> r & 1)
                            read(r);
                if ((i & (1u << 20)) && (i >> 15 & 1))
                    break;
            } else if (top == 6) { // VLDR / VSTR / VLDM / VSTM base
                read(rn);
            } else if (top == 7 && (i & 0x0F000000) == 0x0F000000) { // SVC
                break;
            }
            if (((scan + 4) & 0xfff) == 0 || count >= 15)
                break;
        }
        compiler.Preload(order, count);
    }
    u32 pad_words = 0; // jitpad words in this region (not counted toward the cold-region size)
    while (!ended && n < MaxRegionInstrs) {
        const u32 inst = cpu.memory.Read32(pc);
        const u32 instr_start = static_cast<u32>(e.Ptr() - body);
        const u32 slow_before = compiler.slow_words;
        compiler.cur_index = n;
        Result r = compiler.Instr(inst, pc);
        u32 offset = 0;
        if (r == Result::Unsupported && Compiler::ViaDyncom(inst) &&
            JitTranslateOne(&cpu, pc, &offset)) {
            compiler.RunViaDyncom(pc, offset, inst);
            r = Result::Next;
            g_stats.via_dyncom++;
        }
        if (r == Result::Unsupported) {
            const u32 key = (Bits(inst, 20, 27) << 2) | (Bit(inst, 7) << 1) | Bit(inst, 4);
            slot.stop = static_cast<u16>(key ? key : 1);
            g_stats.stop_example[slot.stop] = inst;
            end_kind = EndUnsupported;
            break;
        }
        if (map_out)
            map_out[n] = (instr_start << 8) | static_cast<u32>(ClassOf(inst));
        if (count_id != ~0u) {
            const int cls = ClassOf(inst);
            if (cls >= 0 && cls < ClsCount) {
                count_region.cls_n[cls]++;
                count_region.cls_w[cls] += static_cast<u32>(e.Ptr() - body) - instr_start -
                                           (compiler.slow_words - slow_before);
            }
        }
        n++;
        pc += 4;
        if (r == Result::Ended) {
            ended = true;
            if ((inst & 0x0e000000) == 0x0a000000 && (inst >> 28) != 0xf)
                end_kind = (inst >> 28) != 0xe ? EndBCond : Bit(inst, 24) ? EndBL : EndB;
            else if ((inst & 0x0f000000) == 0x0f000000 && (inst >> 28) != 0xf)
                end_kind = EndSvc;
            else
                end_kind = EndIndirect;
            break;
        }
        if (g_pad) [[unlikely]] {
            // R1 gate (jitpad): extra words after the instruction; with jitpadskip a branch over
            // them, so they add code size but almost nothing executed
            if (g_pad_skip)
                e.Emit((18u << 26) | ((4u * (g_pad + 1)) & 0x03fffffcu)); // b past the pad
            for (u32 k = 0; k < g_pad; k++)
                e.Emit(0x60000000u); // nop
            pad_words += g_pad + (g_pad_skip ? 1 : 0);
        }
        if ((pc & 0xfff) == 0) {
            end_kind = EndPage;
            break;
        }
        if (g_cold && e.Ptr() - code_next - static_cast<std::ptrdiff_t>(pad_words) >=
                          static_cast<std::ptrdiff_t>(Compiler::ColdRegionWords)) {
            end_kind = EndCold;
            break;
        }
    }
    if (n == 0) {
        // Back to execute mode: left writable, the next jump into JIT code faults (on the console,
        // a whole-system freeze; found with gdb 2026-11-16)
        CodeMemory::EndWrite(code_next, 0);
        slot.state = 2;
        g_stats.failed++;
        return nullptr;
    }
    const u32* const tail = e.Ptr();
    if (!ended)
        compiler.ExitTo(pc);
    compiler.Epilogue();
    compiler.EmitCold();
    Emitter(body).ADDI(BUDGET, BUDGET, -static_cast<s32>(n));
    for (const auto& [at, ran] : compiler.budget_fixups) // jitsb: taken exits give back the rest
        Emitter(at).ADDI(BUDGET, BUDGET, static_cast<s32>(n - ran));
    // The flush below must cover every word written (a short flush leaves stale instructions on
    // the console, which Cemu cannot show)
    ASSERT_MSG(e.Ptr() == code_next + e.Size() / 4, "JIT: flush range does not end at the emit pointer");
    CodeMemory::EndWrite(code_next, e.Size());

    // CITRA_JIT_DUMP=<hex pc>[,<hex pc>...]: log the code of regions starting there
    // battery key jitdump=<hex pc>[,...]: also any region covering one of them, once per start
    static std::vector<u32> dump_pcs = [] {
        std::vector<u32> v;
        std::size_t i = 0;
        while (i < g_dump.size()) {
            const std::size_t j = std::min(g_dump.find(',', i), g_dump.size());
            v.push_back(static_cast<u32>(std::strtoul(g_dump.substr(i, j - i).c_str(), nullptr, 16)));
            i = j + 1;
        }
        return v;
    }();
    static std::unordered_set<u32> dumped;
    const bool covers = std::any_of(dump_pcs.begin(), dump_pcs.end(), [&](u32 a) {
        return a >= slot.pc && a < slot.pc + 4 * n;
    });
    static const char* dump = std::getenv("CITRA_JIT_DUMP");
    if ((covers && dumped.insert(slot.pc).second) ||
        (dump && std::strstr(dump, fmt::format("{:08x}", slot.pc).c_str()))) {
        std::string words;
        for (const u32* w = code_next; w < e.Ptr(); w++)
            words += fmt::format("{:08x}", *w);
        std::string arm;
        for (u32 i = 0; i < n; i++)
            arm += fmt::format("{:08x}", cpu.memory.Read32(slot.pc + 4 * i));
        LOG_INFO(Core_ARM11, "JITDUMP {:08x} n={} arm={} ppc={}", slot.pc, n, arm, words);
        // The log truncates long lines: the whole dump also goes to a file (body offset noted)
#if defined(__WIIU__)
        static FILE* dump_file = std::fopen(Common::WiiUHome("jitdump.txt").c_str(), "a");
#else
        static FILE* dump_file = std::fopen("jitdump.txt", "a");
#endif
        if (dump_file) {
            std::fprintf(dump_file, "JITDUMP %08x n=%u body=%u tail=%u arm=%s ppc=%s\n",
                         static_cast<unsigned>(slot.pc), static_cast<unsigned>(n),
                         static_cast<unsigned>(body - code_next),
                         static_cast<unsigned>(tail - code_next), arm.c_str(), words.c_str());
            std::fflush(dump_file);
        }
    }
    slot.code = reinterpret_cast<RegionFn>(code_next);
    slot.body = body;
    slot.n = static_cast<u8>(n);
    slot.state = 1;
    if (mapping) {
        // Complete the record before counting it (the sampler may interrupt here)
        MapRegion& m = map[map_count];
        m.code = code_next;
        m.body = body;
        m.tail = built_by_tier2 ? e.Ptr() : tail;
        m.end = e.Ptr();
        m.guest = slot.pc;
        m.first = map_instr_next;
        m.n = built_by_tier2 ? 0 : static_cast<u16>(n);
        m.cat_first = map_cat_next;
        m.cat_n = 0;
        if (map_cats && !built_by_tier2 &&
            map_cat_next + compiler.cat_marks.size() <= map_cat_cap) {
            for (const auto& [at, cat] : compiler.cat_marks)
                map_cats[map_cat_next++] = (static_cast<u32>(at - code_next) << 8) | cat;
            m.cat_n = static_cast<u16>(compiler.cat_marks.size());
        }
        if (!built_by_tier2)
            map_instr_next += n;
        asm volatile("" ::: "memory");
        map_count = map_count + 1;
    }
    if (count_id != ~0u && !built_by_tier2) {
        count_region.pc = slot.pc;
        count_region.n = static_cast<u16>(n);
        count_region.end_kind = end_kind;
        FlagAnalysis(cpu.memory, slot.pc, n, count_region);
        if (g_thread_time)
            NoteCallTargets(cpu.memory, slot.pc, n);
        VfpAnalysis(cpu.memory, slot.pc, n, count_region);
        count_region.body = counted_from;
        count_region.end = tail;
        std::vector<std::pair<const u32*, const u32*>> ranges;
        for (const auto& range : compiler.slow_ranges)
            if (range.first >= counted_from && range.second <= tail)
                ranges.push_back(range);
        std::sort(ranges.begin(), ranges.end());
        for (const auto& range : ranges) { // overlapping ranges counted once
            if (!count_region.slow.empty() && range.first <= count_region.slow.back().second) {
                auto& last = count_region.slow.back();
                last.second = std::max(last.second, range.second);
            } else {
                count_region.slow.push_back(range);
            }
        }
        for (const auto& range : count_region.slow)
            count_region.slow_words += static_cast<u32>(range.second - range.first);
        count_region.cat_marks = compiler.cat_marks;
        count_region.exits = compiler.exit_ids;
        count_region.n_spill = compiler.n_spill, count_region.n_evict = compiler.n_evict;
        count_region.n_first_load = compiler.n_first_load, count_region.n_wb_store = compiler.n_wb_store;
        count_region.n_wb_calls = compiler.n_wb_calls, count_region.n_carry_in = compiler.n_carry_in;
        count_region.n_cond_cached = compiler.n_cond_cached;
        count_region.n_cond_uncached = compiler.n_cond_uncached;
        count_region.n_cond_branch = compiler.n_cond_branch;
        u32 nt = 0;
        for (const auto& [stub, target] : compiler.links) {
            if (target == slot.pc)
                count_region.loop = true;
            else if (nt < 2)
                count_region.target[nt++] = target;
        }
        counts->regions.push_back(count_region);
    }
    code_next = e.Ptr();
    g_stats.compiled++;
    g_stats.code_bytes += e.Size();
    if (built_by_tier2) {
        g_stats.tier2_code += e.Size();
    } else {
        g_stats.tier1_code += e.Size();
        g_stats.tier1_instrs += n;
    }
    if (g_stats.compiled <= 64 || (g_stats.compiled & 0x3ff) == 0)
        Trace("[citra jit] compile #%u pc=%08x n=%u code=%p words=%u switches=%u",
              static_cast<unsigned>(g_stats.compiled), static_cast<unsigned>(slot.pc),
              static_cast<unsigned>(n), reinterpret_cast<void*>(slot.code),
              static_cast<unsigned>(e.Size() / 4), CodeMemory::Switches());

    if (g_diag & DiagNoLink) {
        compiler.links.clear();
        pending.clear();
    }
    // Link this region's exits to compiled targets, and waiting exits to this region
    for (const auto& [stub, target] : compiler.links) {
        const Slot& t = slots[(target >> 2) & (SlotCount - 1)];
        if (t.pc == target && t.state == 1)
            Link(stub, t);
        else
            pending.emplace(target, stub);
    }
    const auto [first, last] = pending.equal_range(slot.pc);
    for (auto it = first; it != last; ++it)
        Link(it->second, slot);
    pending.erase(first, last);
    return &slot;
}

} // namespace ArmJitPPC
