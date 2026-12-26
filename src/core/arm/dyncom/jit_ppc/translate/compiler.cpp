// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Instruction entry, conditions, prologue / epilogue and the out-of-line slow paths

#include "core/arm/dyncom/jit_ppc/dyncom_bridge.h"
#include "core/arm/dyncom/jit_ppc/fastmem/fastmem.h"
#include "core/arm/dyncom/jit_ppc/fastmem/sites.h"
#include "core/arm/dyncom/jit_ppc/translate/slow_paths.h"
#include "core/arm/dyncom/jit_ppc/translate/compiler.h"

namespace ArmJitPPC {

void Compiler::EmitCold() {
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

void Compiler::Prologue(u32 pages) {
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

void Compiler::Epilogue() {
    for (u32* b : to_epilogue)
        e.Bind(b);
    StoreFixed(); // C5: back to C++
    e.SUBF(R3, BUDGET, BUDGET0);
    e.LWZ(R0, R1, FrameSize + 4);
    for (u32 r = R14; r <= R31; r++)
        e.LWZ(r, R1, 8 + 4 * static_cast<s32>(r - R14));
    e.MTLR(R0);
    e.ADDI(R1, R1, FrameSize);
    e.BLR();
}

Result Compiler::Instr(u32 inst, u32 pc) {
    if (inst == 0xef000028 && g_jit_svc) { // jitsvc: SVC 0x28 (GetSystemTick), unconditional
        SvcTick();
        return Result::Next;
    }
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

Result Compiler::CachedConditional(u32 inst, u32 pc, u32 cond) {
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

u32 Compiler::CondFlags(u32 cond) {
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

u32* Compiler::CondSkipCached(u32 cond) {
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

Result Compiler::InstrBody(u32 inst, u32 pc, u32 cond) {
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

bool Compiler::Supported(u32 inst) const {
    const u32 op = Bits(inst, 25, 27);
    if (op == 6)
        return (g_vfp_ldst && VfpLoadStoreSupported(inst)) || (g_vfp_movrr && VfpMoveRRSupported(inst));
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
    if (g_vfp_double && o.extreg >= 0 && o.extreg + 4 * 64 < 32760 && o.fpscr >= 0 &&
        o.fpscr < 32760 && VfpDoubleSupported(inst))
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
    if (g_jit_media && MediaSupported(inst)) // before the extend test (UXTB16 shares its mask)
        return true;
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

u32* Compiler::CondSkip(u32 cond) {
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

void Compiler::Body(u32 inst, u32 pc) {
    if ((inst & 0x0fffffff) == 0x0320f000)
        return; // NOP
    if ((inst & 0x0fff0ff0) == 0x016f0f10) {
        Load(Bits(inst, 0, 3), R4);
        e.CNTLZW(R4, R4);
        StoreReg(R4, Bits(inst, 12, 15));
        return;
    }
    if (g_jit_media && MediaSupported(inst)) {
        Media(inst, pc);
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
    if (g_vfp_movrr && VfpMoveRRSupported(inst)) {
        VfpMoveRR(inst);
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
    if (g_vfp_double && Supported(inst) && VfpDoubleSupported(inst)) {
        VfpDouble(inst);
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

} // namespace ArmJitPPC
