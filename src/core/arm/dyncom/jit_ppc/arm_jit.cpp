// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Every compiled instruction follows the dyncom handler it replaces, including its order of
// effects (address writeback before the access, the value STR reads after writeback, ...).
// Anything else ends the region and dyncom runs it.

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include "common/assert.h"
#include "common/logging/log.h"
#include "core/arm/dyncom/jit_ppc/arm_jit.h"
#include "core/arm/dyncom/jit_ppc/code_memory.h"
#include "core/arm/dyncom/jit_ppc/ppc_emitter.h"
#include "core/arm/skyeye_common/armstate.h"
#if defined(__WIIU__)
#include <coreinit/codegen.h>
#include <coreinit/core.h>
#include <optional>
#include <unordered_map>
#include <unordered_set>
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

namespace ArmJitPPC {

bool g_enabled = false;
u32 g_diag = 0;
bool g_vfp_ldst = false;
bool g_vfp_cdp = false;
bool g_vfp_move = false;
bool g_vfp_fast = false;
bool g_tier2 = false;
u32 g_tier2_opt = 0x1eff;
bool g_fptest = false;
void (*g_trace)(const char* line, int len) = nullptr;
Stats g_stats;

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
u32 Read32(ARMul_State* cpu, u32 addr) {
    return cpu->ReadMemory32(addr);
}
u32 Read16(ARMul_State* cpu, u32 addr) {
    return cpu->ReadMemory16(addr);
}
u32 Read8(ARMul_State* cpu, u32 addr) {
    return cpu->ReadMemory8(addr);
}
void Write32(ARMul_State* cpu, u32 addr, u32 value) {
    cpu->WriteMemory32(addr, value);
}
void Write16(ARMul_State* cpu, u32 addr, u32 value) {
    cpu->WriteMemory16(addr, static_cast<u16>(value));
}
void Write8(ARMul_State* cpu, u32 addr, u32 value) {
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
        Forget();
    }

    // u32 region(ARMul_State* cpu, u32 budget): returns the instructions it ran (regions it
    // links to included). Linked regions enter at their body, after this.
    void Prologue(u32 pages) {
        e.STWU(R1, R1, -FrameSize);
        e.MFLR(R0);
        e.STW(R0, R1, FrameSize + 4);
        for (u32 r = R14; r <= R31; r++)
            e.STW(r, R1, 8 + 4 * static_cast<s32>(r - R14));
        e.MR(CPU, R3);
        e.MR(BUDGET0, R4);
        e.MR(BUDGET, R4);
        e.LoadImm(PAGES, pages);
    }

    void Epilogue() {
        for (u32* b : to_epilogue)
            e.Bind(b);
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
        WriteBack();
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
        WriteBack();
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
    static constexpr u32 F_N = 16, F_Z = 17, F_C = 18, F_V = 19, GuestCount = 20, Pool = 12;
    s8 host[GuestCount];
    bool dirty[GuestCount];
    s8 owner[Pool];
    u32 victim = 0;
    bool caching = true;
    // Dry run of a conditional instruction: records the guest state it touches, emits nothing
    bool recording = false;
    u32 used = 0;
    u32 pinned = 0;

    void Forget() {
        std::fill(std::begin(host), std::end(host), -1);
        std::fill(std::begin(dirty), std::end(dirty), false);
        std::fill(std::begin(owner), std::end(owner), -1);
    }
    s32 Off(u32 g) const {
        return g < 16 ? o.reg[g] : g == F_N ? o.n : g == F_Z ? o.z : g == F_C ? o.c : o.v;
    }
    u32 HostReg(u32 g, bool load) {
        if (recording) {
            used |= 1u << g;
            return R14;
        }
        if (host[g] >= 0)
            return R14 + host[g];
        s32 slot = -1;
        for (u32 i = 0; i < Pool && slot < 0; i++)
            if (owner[i] < 0)
                slot = static_cast<s32>(i);
        while (slot < 0) {
            if (!(pinned & (1u << owner[victim])))
                slot = static_cast<s32>(victim);
            victim = (victim + 1) % Pool;
        }
        if (owner[slot] >= 0) {
            const u32 old = static_cast<u32>(owner[slot]);
            if (dirty[old])
                e.STW(R14 + slot, CPU, Off(old));
            host[old] = -1;
            dirty[old] = false;
        }
        owner[slot] = static_cast<s8>(g);
        host[g] = static_cast<s8>(slot);
        dirty[g] = false;
        if (load)
            e.LWZ(R14 + slot, CPU, Off(g));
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
    /// Emits the stores of dirty cached state (the compile-time state is left as it is)
    void WriteBack() {
        for (u32 g = 0; g < GuestCount; g++)
            if (host[g] >= 0 && dirty[g])
                e.STW(R14 + host[g], CPU, Off(g));
    }
    void Flush() {
        WriteBack();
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
        Flush();
        SetPC(pc);
        e.MR(R3, CPU);
        e.LoadImm(R4, offset);
        e.LI(R5, static_cast<s16>(OneClassOf(inst)));
        e.CallAbs(reinterpret_cast<const void*>(&JitRunOne));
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
        if (cond != 0xe && cond != 0xf && (Supported(inst) || ViaDyncom(inst))) {
            Flush();
            caching = false;
            const Result r = InstrBody(inst, pc, cond);
            caching = true;
            return r;
        }
        return InstrBody(inst, pc, cond);
    }

    // A conditional, non-branching instruction with its guest state cached: a dry run finds the
    // registers and flags it touches, they are loaded (and pinned) before the condition check,
    // so the skip path and the executed path leave the cache in the same state
    Result CachedConditional(u32 inst, u32 pc, u32 cond) {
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
        if (__builtin_popcount(need) > 9) { // leave room: run it uncached
            Flush();
            caching = false;
            u32* skip = CondSkip(cond);
            Body(inst, pc);
            if (skip)
                e.Bind(skip);
            caching = true;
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

    // Single-precision VADD/VSUB/VMUL natively when FPSCR is plain (no vector length/stride,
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
        u32* done = e.B();
        e.Bind(vector);
        e.MR(R3, CPU);
        e.LoadImm(R4, inst);
        e.CallAbs(reinterpret_cast<const void*>(&JitVfpCdp));
        e.Bind(done);
    }

    static bool VfpFastSupported(u32 inst) {
        if ((inst >> 28) == 0xf || Bits(inst, 24, 27) != 0xe || Bit(inst, 4) || Bits(inst, 8, 11) != 10)
            return false;
        const u32 opc = (Bit(inst, 23) << 2) | (Bit(inst, 21) << 1) | Bit(inst, 20);
        return opc == 3 || (opc == 2 && !Bit(inst, 6));
    }

    void VfpFast(u32 inst) {
        const auto slot = [this](u32 s) { return o.extreg + static_cast<s32>(4 * s); };
        const s32 sd = slot((Bits(inst, 12, 15) << 1) | Bit(inst, 22));
        const s32 sn = slot((Bits(inst, 16, 19) << 1) | Bit(inst, 7));
        const s32 sm = slot((Bits(inst, 0, 3) << 1) | Bit(inst, 5));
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
        e.LWZ(R5, CPU, sn);
        slow[1] = normal(R5);
        e.LWZ(R5, CPU, sm);
        slow[2] = normal(R5);
        e.LFS(1, CPU, sn);
        e.LFS(2, CPU, sm);
        const u32 opc = (Bit(inst, 23) << 2) | (Bit(inst, 21) << 1) | Bit(inst, 20);
        if (opc == 2)
            e.FMULS(3, 1, 2);
        else if (Bit(inst, 6))
            e.FSUBS(3, 1, 2);
        else
            e.FADDS(3, 1, 2);
        e.MFFS(4);
        e.STFD(4, R1, 80);
        e.STFS(3, R1, 88);
        e.LWZ(R8, R1, 88);
        slow[3] = normal(R8);
        e.STW(R8, CPU, sd);
        e.LWZ(R9, R1, 84);
        e.RLWINM(R9, R9, 0, 14, 14, true); // FPSCR[FI]: the result was rounded
        u32* exact = e.BC(EQ, true);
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
    void StoreNZ(u32 result) {
        e.RLWINM(R0, result, 1, 31, 31);
        Store(R0, F_N);
        e.CNTLZW(R0, result);
        e.SRWI(R0, R0, 5);
        Store(R0, F_Z);
    }
    // Carry flag (0/1) -> XER[CA]
    void CarryIn() {
        Load(F_C, R0);
        e.ADDIC(R0, R0, -1);
    }
    // XER[CA] -> dst (0/1)
    void CarryOut(u32 dst) {
        e.LI(dst, 0);
        e.ADDZE(dst, dst);
    }

    /// Branches over the instruction when the condition fails; nullptr for AL.
    u32* CondSkip(u32 cond) {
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
    void ShifterOperand(u32 inst, u32 pc, u32 out, bool want_carry, u32 carry) {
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
            return;
        }
        const u32 type = Bits(inst, 5, 6), amount = Bits(inst, 7, 11);
        LoadReg(R7, Bits(inst, 0, 3), pc);
        switch (type) {
        case 0: // LSL
            if (amount == 0) {
                e.MR(out, R7);
                if (want_carry)
                    Load(F_C, carry);
            } else {
                if (want_carry)
                    e.RLWINM(carry, R7, amount, 31, 31);
                e.SLWI(out, R7, amount);
            }
            break;
        case 1: // LSR (#0 means 32)
            if (amount == 0) {
                if (want_carry)
                    e.SRWI(carry, R7, 31);
                e.LI(out, 0);
            } else {
                if (want_carry)
                    e.RLWINM(carry, R7, (33 - amount) & 31, 31, 31);
                e.SRWI(out, R7, amount);
            }
            break;
        case 2: // ASR (#0 means 32)
            if (want_carry) {
                if (amount == 0)
                    e.SRWI(carry, R7, 31);
                else
                    e.RLWINM(carry, R7, (33 - amount) & 31, 31, 31);
            }
            e.SRAWI(out, R7, amount == 0 ? 31 : amount);
            break;
        case 3: // ROR (#0 means RRX)
            if (amount == 0) {
                Load(F_C, R0);
                if (want_carry)
                    e.ANDI_(carry, R7, 1);
                e.SRWI(out, R7, 1);
                e.RLWIMI(out, R0, 31, 0, 0);
            } else {
                if (want_carry)
                    e.RLWINM(carry, R7, (33 - amount) & 31, 31, 31);
                e.ROTRWI(out, R7, amount);
            }
            break;
        }
    }

    void DataProcessing(u32 inst, u32 pc) {
        const u32 opcode = Bits(inst, 21, 24);
        const bool s = Bit(inst, 20);
        const u32 rn = Bits(inst, 16, 19), rd = Bits(inst, 12, 15);
        const bool logical = opcode == 0 || opcode == 1 || opcode == 8 || opcode == 9 ||
                             opcode >= 12;
        const bool writes_rd = opcode < 8 || opcode > 11;
        // r4 = Rn, r5 = operand 2, r6 = shifter carry, r8 = result, r6/r9 = C/V
        ShifterOperand(inst, pc, R5, logical && s, R6);
        if (opcode != 13 && opcode != 15)
            LoadReg(R4, rn, pc);

        switch (opcode) {
        case 0: case 8: e.AND(R8, R4, R5); break;
        case 1: case 9: e.XOR(R8, R4, R5); break;
        case 12: e.OR(R8, R4, R5); break;
        case 13: e.MR(R8, R5); break;
        case 14: e.ANDC(R8, R4, R5); break;
        case 15: e.NOT(R8, R5); break;
        case 4: case 11: e.ADDC(R8, R4, R5); break;         // ADD, CMN
        case 5: CarryIn(); e.ADDE(R8, R4, R5); break;       // ADC
        case 2: case 10: e.SUBFC(R8, R5, R4); break;        // SUB, CMP: r4 - r5
        case 6: CarryIn(); e.SUBFE(R8, R5, R4); break;      // SBC: r4 + ~r5 + C
        case 3: e.SUBFC(R8, R4, R5); break;                 // RSB: r5 - r4
        case 7: CarryIn(); e.SUBFE(R8, R4, R5); break;      // RSC
        }
        if (s) {
            if (!logical) {
                CarryOut(R6);
                // V: additions ((a ^ r) & (b ^ r)), subtractions ((a ^ b) & (a ^ r)), a = minuend
                const bool add = opcode == 4 || opcode == 5 || opcode == 11;
                const bool reverse = opcode == 3 || opcode == 7;
                const u32 a = reverse ? R5 : R4, b = reverse ? R4 : R5;
                if (add) {
                    e.XOR(R9, R4, R8);
                    e.XOR(R10, R5, R8);
                } else {
                    e.XOR(R9, a, b);
                    e.XOR(R10, a, R8);
                }
                e.AND(R9, R9, R10);
                e.SRWI(R9, R9, 31);
                Store(R9, F_V);
            }
            StoreNZ(R8);
            Store(R6, F_C);
        }
        if (writes_rd)
            StoreReg(R8, rd);
    }

    // Address in r5 -> value in r8 (width 4/2/1, zero-extended); clobbers r0, r3-r12
    void EmitRead(u32 width, u32 pc) {
        e.RLWINM(R6, R5, 22, 10, 29);
        e.LWZX(R6, PAGES, R6);
        e.CMPWI(0, R6, 0);
        u32* slow1 = e.BC(EQ, true);
        u32* slow2 = nullptr;
        if (width > 1) {
            e.ANDI_(R0, R5, width - 1);
            slow2 = e.BC(EQ, false);
        }
        e.RLWINM(R7, R5, 0, 20, 31);
        if (width == 4)
            e.LWBRX(R8, R6, R7);
        else if (width == 2)
            e.LHBRX(R8, R6, R7);
        else
            e.LBZX(R8, R6, R7);
        u32* done = e.B();
        e.Bind(slow1);
        if (slow2)
            e.Bind(slow2);
        SetPC(pc);
        e.MR(R3, CPU);
        e.MR(R4, R5);
        e.CallAbs(width == 4   ? reinterpret_cast<const void*>(&Read32)
                  : width == 2 ? reinterpret_cast<const void*>(&Read16)
                               : reinterpret_cast<const void*>(&Read8));
        e.MR(R8, R3);
        e.Bind(done);
    }

    // Address in r5, value in r8
    void EmitWrite(u32 width, u32 pc) {
        e.RLWINM(R6, R5, 22, 10, 29);
        e.LWZX(R6, PAGES, R6);
        e.CMPWI(0, R6, 0);
        u32* slow1 = e.BC(EQ, true);
        u32* slow2 = nullptr;
        if (width > 1) {
            e.ANDI_(R0, R5, width - 1);
            slow2 = e.BC(EQ, false);
        }
        e.RLWINM(R7, R5, 0, 20, 31);
        if (width == 4)
            e.STWBRX(R8, R6, R7);
        else if (width == 2)
            e.STHBRX(R8, R6, R7);
        else
            e.STBX(R8, R6, R7);
        u32* done = e.B();
        e.Bind(slow1);
        if (slow2)
            e.Bind(slow2);
        SetPC(pc);
        e.MR(R3, CPU);
        e.MR(R4, R5);
        e.MR(R5, R8);
        e.CallAbs(width == 4   ? reinterpret_cast<const void*>(&Write32)
                  : width == 2 ? reinterpret_cast<const void*>(&Write16)
                               : reinterpret_cast<const void*>(&Write8));
        e.Bind(done);
    }

    // Base (r4) and offset (r10) -> address in r5, writeback done (dyncom's get_addr)
    void Address(u32 inst, u32 pc, bool have_offset_reg, u32 imm_offset) {
        const bool p = Bit(inst, 24), u = Bit(inst, 23), w = Bit(inst, 21);
        const u32 rn = Bits(inst, 16, 19);
        // Rn = PC reads the word-aligned PC + 8
        if (rn == 15)
            e.LoadImm(R4, (pc & ~3u) + 8);
        else
            Load(rn, R4);
        if (!have_offset_reg)
            e.LoadImm(R10, imm_offset);
        const auto apply = [&](u32 dst) {
            if (u)
                e.ADD(dst, R4, R10);
            else
                e.SUBF(dst, R10, R4);
        };
        if (p) {
            apply(R5);
            if (w)
                StoreReg(R5, rn);
        } else {
            e.MR(R5, R4);
            apply(R9);
            StoreReg(R9, rn);
        }
    }

    void LoadStore(u32 inst, u32 pc) {
        const bool reg = Bit(inst, 25), byte = Bit(inst, 22), load = Bit(inst, 20);
        const u32 rd = Bits(inst, 12, 15);
        if (reg) {
            // Scaled register offset (dyncom's LnSWoUB(Scaled*)): no carry out
            const u32 type = Bits(inst, 5, 6), amount = Bits(inst, 7, 11);
            Load(Bits(inst, 0, 3), R7);
            switch (type) {
            case 0: e.SLWI(R10, R7, amount); break;
            case 1:
                if (amount == 0)
                    e.LI(R10, 0);
                else
                    e.SRWI(R10, R7, amount);
                break;
            case 2: e.SRAWI(R10, R7, amount == 0 ? 31 : amount); break;
            case 3:
                if (amount == 0) {
                    Load(F_C, R0);
                    e.SRWI(R10, R7, 1);
                    e.RLWIMI(R10, R0, 31, 0, 0);
                } else {
                    e.ROTRWI(R10, R7, amount);
                }
                break;
            }
            Address(inst, pc, true, 0);
        } else {
            Address(inst, pc, false, Bits(inst, 0, 11));
        }
        if (load) {
            EmitRead(byte ? 1 : 4, pc);
            if (rd == 15) {
                e.ANDI_(R4, R8, 1);
                e.STW(R4, CPU, o.t);
                e.RLWINM(R8, R8, 0, 0, 30);
            }
            StoreReg(R8, rd);
        } else {
            Load(rd, R8); // read after writeback, as dyncom does
            EmitWrite(byte ? 1 : 4, pc);
        }
    }

    void ExtraLoadStore(u32 inst, u32 pc) {
        const bool imm = Bit(inst, 22), load = Bit(inst, 20);
        const u32 sh = Bits(inst, 5, 6), rd = Bits(inst, 12, 15);
        if (imm) {
            Address(inst, pc, false, (Bits(inst, 8, 11) << 4) | Bits(inst, 0, 3));
        } else {
            Load(Bits(inst, 0, 3), R10);
            Address(inst, pc, true, 0);
        }
        if (load) {
            EmitRead(sh == 2 ? 1 : 2, pc);
            if (sh == 2)
                e.EXTSB(R8, R8);
            else if (sh == 3)
                e.EXTSH(R8, R8);
            StoreReg(R8, rd);
        } else {
            Load(rd, R8);
            EmitWrite(2, pc);
        }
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
            e.ADDI(R4, OLDBASE, u ? bytes : -bytes);
            StoreReg(R4, rn);
        }
        for (u32 i = 0; i < 16; i++) {
            if (!Bit(list, i))
                continue;
            e.MR(R5, MADDR);
            if (load) {
                EmitRead(4, pc);
                if (i == 15) {
                    e.ANDI_(R4, R8, 1);
                    e.STW(R4, CPU, o.t);
                    e.RLWINM(R8, R8, 0, 0, 30);
                }
                StoreReg(R8, i);
            } else {
                if (i == rn)
                    e.MR(R8, OLDBASE);
                else
                    Load(i, R8);
                EmitWrite(4, pc);
            }
            e.ADDI(MADDR, MADDR, 4);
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
    cpu.ExtReg = saved_ext;
    cpu.VFP[VFP_FPSCR] = saved_fpscr;
}
#endif

Jit::Jit(ARMul_State& cpu_) : cpu(cpu_), slots(SlotCount) {
    const std::size_t slice_bytes = (CodeMemory::Capacity() / SliceCores) & ~std::size_t{4095};
    code_start = static_cast<u32*>(CodeMemory::Alloc(slice_bytes, "ARM JIT core slice"));
    code_next = code_start;
    code_end = code_start ? code_start + slice_bytes / 4 : nullptr;
    EmitDispatcher();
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
    e.MTCTR(R10);
    e.BCTR();
    for (u32* b : {to_exit1, to_exit2, to_exit3, to_exit4})
        e.Bind(b);
    e.SUBF(R3, BUDGET, BUDGET0);
    e.LWZ(R0, R1, FrameSize + 4);
    for (u32 r = R14; r <= R31; r++)
        e.LWZ(r, R1, 8 + 4 * static_cast<s32>(r - R14));
    e.MTLR(R0);
    e.ADDI(R1, R1, FrameSize);
    e.BLR();
    CodeMemory::EndWrite(start, e.Size());
    dispatcher = start;
    code_next = e.Ptr();
#endif
}

Jit::~Jit() {
    CodeMemory::Free(code_start);
}

void Jit::Link(u32* stub, const Slot& target) {
    CodeMemory::BeginWrite();
    Emitter p(stub);
    p.CMPLWI(0, BUDGET, target.n);
    u32* const exit = stub + 3;
    Emitter::Bind(p.BC(LT, true), exit);
    Emitter::Bind(p.B(), target.body);
    CodeMemory::EndWrite(stub, 12);
    g_stats.links++;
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
    pending.clear();
    std::fill(slots.begin(), slots.end(), Slot{});
    code_next = code_start;
    EmitDispatcher();
    g_stats.flushes++;
}

const Jit::Slot* Jit::Compile(Slot& slot) {
#if defined(__WIIU__)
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
    compiler.Prologue(pages);
    u32* const body = e.Ptr();
    e.ADDI(BUDGET, BUDGET, 0); // -n, patched below
    u32 pc = slot.pc;
    u32 n = 0;
    bool ended = false;
    bool built_by_tier2 = false;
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
        }
    }
#endif
    while (!ended && n < MaxRegionInstrs) {
        const u32 inst = cpu.memory.Read32(pc);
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
            break;
        }
        n++;
        pc += 4;
        if (r == Result::Ended) {
            ended = true;
            break;
        }
        if ((pc & 0xfff) == 0)
            break;
    }
    if (n == 0) {
        // Back to execute mode: left writable, the next jump into JIT code faults (on the console,
        // a whole-system freeze; found with gdb 2026-11-16)
        CodeMemory::EndWrite(code_next, 0);
        slot.state = 2;
        g_stats.failed++;
        return nullptr;
    }
    if (!ended)
        compiler.ExitTo(pc);
    compiler.Epilogue();
    Emitter(body).ADDI(BUDGET, BUDGET, -static_cast<s32>(n));
    // The flush below must cover every word written (a short flush leaves stale instructions on
    // the console, which Cemu cannot show)
    ASSERT_MSG(e.Ptr() == code_next + e.Size() / 4, "JIT: flush range does not end at the emit pointer");
    CodeMemory::EndWrite(code_next, e.Size());

    // CITRA_JIT_DUMP=<hex pc>[,<hex pc>...]: log the code of regions starting there
    static const char* dump = std::getenv("CITRA_JIT_DUMP");
    if (dump && std::strstr(dump, fmt::format("{:08x}", slot.pc).c_str())) {
        std::string words;
        for (const u32* w = code_next; w < e.Ptr(); w++)
            words += fmt::format("{:08x}", *w);
        LOG_INFO(Core_ARM11, "JITDUMP {:08x} n={} arm={} ppc={}", slot.pc, n,
                 [&] {
                     std::string a;
                     for (u32 i = 0; i < n; i++)
                         a += fmt::format("{:08x}", cpu.memory.Read32(slot.pc + 4 * i));
                     return a;
                 }(),
                 words);
    }
    slot.code = reinterpret_cast<RegionFn>(code_next);
    slot.body = body;
    slot.n = static_cast<u8>(n);
    slot.state = 1;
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
