// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Single and block loads / stores: addressing, writeback, the transfers

#include "common/assert.h"
#include "core/arm/dyncom/jit_ppc/translate/compiler.h"

namespace ArmJitPPC {

bool Compiler::ExtraLoadStoreSupported(u32 inst) const {
    if (Bits(inst, 25, 27) != 0 || !Bit(inst, 7) || !Bit(inst, 4))
        return false;
    const u32 sh = Bits(inst, 5, 6);
    const bool load = Bit(inst, 20);
    const bool p = Bit(inst, 24), w = Bit(inst, 21), imm = Bit(inst, 22);
    const u32 rn = Bits(inst, 16, 19), rd = Bits(inst, 12, 15), rm = Bits(inst, 0, 3);
    if (sh >= 2 && !load) { // jitdual: LDRD / STRD (Rd even, below r14; no writeback into the pair)
        if (!g_dual || (rd & 1) || rd > 12 || (!p && w) || (!imm && rm == 15))
            return false;
        return (p && !w) || (rn != 15 && rn != rd && rn != rd + 1);
    }
    if (sh == 0 || (!load && sh != 1)) // multiplies/SWP
        return false;
    if (!p && w)
        return false;
    if (rd == 15 || (!imm && rm == 15))
        return false;
    const bool writeback = !p || w;
    if (writeback && (rn == 15 || rn == rd))
        return false;
    return true;
}

bool Compiler::LoadStoreSupported(u32 inst) const {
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

bool Compiler::BlockTransferSupported(u32 inst) const {
    const u32 rn = Bits(inst, 16, 19);
    const u32 list = Bits(inst, 0, 15);
    if (Bit(inst, 22) || rn == 15 || list == 0) // user-bank / exception-return forms
        return false;
    if (!Bit(inst, 20) && Bit(inst, 15)) // STM with PC
        return false;
    return true;
}

void Compiler::Address(u32 inst, u32 pc, bool have_offset_reg, u32 imm_offset) {
    const bool p = Bit(inst, 24), u = Bit(inst, 23), w = Bit(inst, 21);
    const u32 rn = Bits(inst, 16, 19);
    // Rn = PC reads the word-aligned PC (+ 8, Thumb + 4); with jitfwd the base is Rn's cached register and
    // an immediate offset (12 bits) goes into one addi
    u32 base = R4;
    if (rn == 15)
        e.LoadImm(R4, PcReadAligned(pc));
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

void Compiler::CountLdSt(u32 inst) {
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

void Compiler::LoadStore(u32 inst, u32 pc) {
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

void Compiler::ExtraLoadStore(u32 inst, u32 pc) {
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
    if (!load && sh >= 2) {
        // LDRD / STRD: dyncom writes Rn back in the address step, then the words at addr and
        // addr + 4 (two accesses, no LPAE); STRD reads Rd, Rd+1 after the writeback
        e.MR(MADDR, R5);
        for (u32 i = 0; i < 2; i++) {
            if (i)
                e.ADDI(R5, MADDR, 4);
            if (sh == 2) {
                const u32 v = Dst(rd + i, R8, false, false);
                EmitRead(4, pc, v);
                if (v == R8)
                    StoreReg(R8, rd + i);
            } else {
                u32 v = R8;
                if (Fwd())
                    v = Src(rd + i, pc, R8, false);
                else
                    Load(rd + i, R8);
                EmitWrite(4, pc, v);
            }
        }
    } else if (load) {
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

void Compiler::BlockTransfer(u32 inst, u32 pc) {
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
        e.Bind(done);
    }
}

} // namespace ArmJitPPC
