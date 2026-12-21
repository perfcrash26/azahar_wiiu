// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// VLDR / VSTR / VLDM / VSTM (VPUSH / VPOP)

#include "core/arm/dyncom/jit_ppc/translate/compiler.h"

namespace ArmJitPPC {

bool Compiler::VfpLoadStoreSupported(u32 inst) const {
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

u32 Compiler::VfpFirstWord(u32 inst) {
    const u32 vd = Bits(inst, 12, 15), d = Bit(inst, 22);
    return Bits(inst, 8, 11) == 10 ? (vd << 1 | d) : 2 * (vd | (d << 4));
}

void Compiler::VfpLoadStore(u32 inst, u32 pc) {
    const bool p = Bit(inst, 24), u = Bit(inst, 23), w = Bit(inst, 21), load = Bit(inst, 20);
    const bool single = Bits(inst, 8, 11) == 10, vldr = p && !w;
    const u32 rn = Bits(inst, 16, 19), imm32 = Bits(inst, 0, 7) * 4;
    const u32 first = VfpFirstWord(inst);
    const u32 words = vldr ? (single ? 1 : 2) : Bits(inst, 0, 7);
    if (g_vfp_addr && vldr && words == 1) {
        // jitvaddr: VLDR/VSTR of one word: the address straight into r5 (one addi from Rn's
        // cached register, or a constant for PC-relative), no MADDR bookkeeping
        const s32 off = u ? static_cast<s32>(imm32) : -static_cast<s32>(imm32);
        if (rn == 15) {
            e.LoadImm(R5, PcReadAligned(pc) + static_cast<u32>(off));
        } else {
            const u32 pin_save = pinned;
            const u32 base = Fwd() ? Src(rn, pc, R5, false) : (Load(rn, R5), R5);
            e.ADDI(R5, base, off);
            pinned = pin_save;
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
        e.LoadImm(OLDBASE, PcReadAligned(pc));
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

bool Compiler::VfpMoveRRSupported(u32 inst) const {
    if ((inst >> 28) == 0xf || (inst & 0x0fe00ed0) != 0x0c400a10)
        return false;
    if (o.extreg < 0 || o.extreg + 4 * 64 > 32760)
        return false;
    const u32 t = Bits(inst, 12, 15), t2 = Bits(inst, 16, 19);
    if (t == 15 || t2 == 15 || (Bit(inst, 20) && t == t2))
        return false;
    const bool single = Bits(inst, 8, 11) == 10;
    return !single || ((Bits(inst, 0, 3) << 1) | Bit(inst, 5)) < 31;
}

void Compiler::VfpMoveRR(u32 inst) {
    const bool single = Bits(inst, 8, 11) == 10;
    const u32 t = Bits(inst, 12, 15), t2 = Bits(inst, 16, 19);
    // the two words: Sm, Sm+1, or Dm's low and high word (ExtReg[2m], ExtReg[2m + 1])
    const u32 first = single ? (Bits(inst, 0, 3) << 1) | Bit(inst, 5) : 2 * ((Bit(inst, 5) << 4) | Bits(inst, 0, 3));
    const s32 lo = o.extreg + static_cast<s32>(4 * first), hi = lo + 4;
    if (Bit(inst, 20)) { // to the core registers
        e.LWZ(R4, CPU, lo);
        StoreReg(R4, t);
        e.LWZ(R4, CPU, hi);
        StoreReg(R4, t2);
    } else {
        Load(t, R4);
        e.STW(R4, CPU, lo);
        Load(t2, R4);
        e.STW(R4, CPU, hi);
    }
}

} // namespace ArmJitPPC
