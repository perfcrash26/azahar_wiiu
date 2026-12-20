// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Data processing, multiplies, extends and the flags they set

#include "core/arm/dyncom/jit_ppc/translate/compiler.h"

namespace ArmJitPPC {

bool Compiler::IsMultiply(u32 inst) {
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

void Compiler::Multiply(u32 inst) {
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

bool Compiler::DataProcessingSupported(u32 inst) const {
    const bool imm = Bit(inst, 25);
    if (!imm && Bit(inst, 4)) {
        // register-shifted operands (jitregshift); bit 7 set: multiplies, extra loads/stores.
        // dyncom reads PC as pc + 8 here (ARM says + 12): any PC operand stays in dyncom
        if (Bit(inst, 7) || !g_reg_shift || Bits(inst, 16, 19) == 15 || Bits(inst, 8, 11) == 15 ||
            Bits(inst, 0, 3) == 15)
            return false;
    }
    const u32 opcode = Bits(inst, 21, 24);
    const bool s = Bit(inst, 20);
    if (opcode >= 8 && opcode <= 11 && !s) // MRS/MSR/... live here
        return false;
    const u32 rd = Bits(inst, 12, 15);
    const bool writes_rd = opcode < 8 || opcode > 11;
    return !(writes_rd && rd == 15);
}

void Compiler::StoreNZ(u32 result) {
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

void Compiler::CarryIn() {
    if (Fwd()) {
        e.ADDIC(R0, HostReg(F_C, true), -1);
        return;
    }
    Load(F_C, R0);
    e.ADDIC(R0, R0, -1);
}

void Compiler::CarryOut(u32 dst) {
    e.LI(dst, 0);
    e.ADDZE(dst, dst);
}

void Compiler::Extend(u32 inst) {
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

u32 Compiler::ShifterOperand(u32 inst, u32 pc, u32 out, bool want_carry, u32 carry) {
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
    if (Bit(inst, 4))
        return RegShiftOperand(inst, pc, out, want_carry, carry);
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

u32 Compiler::RegShiftOperand(u32 inst, u32 pc, u32 out, bool want_carry, u32 carry) {
    // jitregshift: dyncom's DPO(*ByRegister), branch-free. a = Rs & 0xff. PPC slw / srw / sraw
    // take a 6-bit amount (32-63: all bits out), so amounts of 32 and up get the low 6 bits set
    // ("saturated") and give ARM's results; a = 0 keeps Rm and the old C.
    const u32 type = Bits(inst, 5, 6);
    const u32 src = Src(Bits(inst, 0, 3), pc, R7);
    const u32 rs = Src(Bits(inst, 8, 11), pc, R9);
    if (want_carry)
        Load(F_C, R12); // the carry when a = 0
    e.RLWINM(R10, rs, 0, 24, 31);
    const auto saturate = [this](u32 dst, u32 value) { // dst = value | (value & 0xe0 ? 63 : 0)
        e.ANDI_(R0, value, 0xe0);
        e.NEG(R0, R0);
        e.SRWI(R0, R0, 26);
        e.OR(dst, value, R0);
    };
    switch (type) {
    case 0: saturate(R11, R10); e.SLW(out, src, R11); break;
    case 1: saturate(R11, R10); e.SRW(out, src, R11); break;
    case 2: saturate(R11, R10); e.SRAW(out, src, R11); break;
    case 3: // ROR by a & 31 (rlwnm rotates left by the low 5 bits)
        e.NEG(R0, R10);
        e.RLWNM(out, src, R0, 0, 31);
        break;
    }
    if (!want_carry)
        return out;
    // carry: the last bit shifted out, bit (a - 1) of Rm counted from the shift's side
    if (type == 3) {
        // a & 31 = 0 (a != 0): bit 31; else bit (a & 31) - 1: rotate right by (a - 1) & 31
        e.SUBFIC(R0, R10, 1);
        e.RLWNM(carry, src, R0, 31, 31);
    } else {
        e.ADDI(R11, R10, -1);
        saturate(R11, R11); // a >= 33: LSL / LSR shift everything out (0), ASR leaves the sign
        if (type == 0) {
            e.SLW(carry, src, R11); // a = 32: bit 0
            e.SRWI(carry, carry, 31);
        } else {
            if (type == 1)
                e.SRW(carry, src, R11); // a = 32: bit 31
            else
                e.SRAW(carry, src, R11); // a >= 32: bit 31
            e.ANDI_(carry, carry, 1);
        }
    }
    // a = 0: the old C (mask m = a == 0 ? ~0 : 0; carry ^= (carry ^ C) & m)
    e.CNTLZW(R0, R10);
    e.SRWI(R0, R0, 5);
    e.NEG(R0, R0);
    e.XOR(R11, carry, R12);
    e.AND(R11, R11, R0);
    e.XOR(carry, carry, R11);
    return out;
}

void Compiler::DataProcessing(u32 inst, u32 pc) {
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
        const bool rd_read = (uses_rn && rd == rn) || (!Bit(inst, 25) && rd == Bits(inst, 0, 3)) ||
                             (!Bit(inst, 25) && Bit(inst, 4) && rd == Bits(inst, 8, 11));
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

} // namespace ArmJitPPC
