// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// jitmedia (Exp7; default on, jitmedia=0 turns it off): ARMv6 media instructions compiled natively
// instead of handed back
// to dyncom one at a time (55-60 % of core-1 ARM time in Fire Emblem Echoes' video deblocker). SWAR on 32-bit
// GPRs; translate/media_swar.h holds the same sequences step by step (host-tested) and the rotate / mask tables
// used here. The GE flags stay in ARMul_State::Cpsr bits 19:16 (dyncom's copy): setters rlwimi them in, sel reads
// them. Operands come from the register cache (Src / Dst); conditions take the usual cached-conditional path.

#include "core/arm/dyncom/jit_ppc/translate/compiler.h"
#include "core/arm/dyncom/jit_ppc/translate/media_swar.h"

namespace ArmJitPPC {

bool Compiler::MediaSupported(u32 inst) const {
    return (inst >> 28) != 0xf && o.cpsr >= 0 && o.cpsr < 32760 &&
           MediaSwar::Decode(inst) != MediaSwar::Op::None;
}

void Compiler::EmitGeBytes(u32 m, bool invert) {
    e.LWZ(R0, CPU, o.cpsr);
    for (const MediaSwar::RotBit& r : MediaSwar::GeFromBytes)
        e.RLWIMI(R0, m, r.sh, r.bit, r.bit);
    if (invert)
        e.XORIS(R0, R0, 0x000f);
    e.STW(R0, CPU, o.cpsr);
}

void Compiler::EmitGeHalves(u32 lo, u32 hi, bool invert) {
    using MediaSwar::GeFromHalves;
    e.LWZ(R0, CPU, o.cpsr);
    e.RLWIMI(R0, lo, GeFromHalves[0].sh, GeFromHalves[0].bit, GeFromHalves[0].bit);
    e.RLWIMI(R0, lo, GeFromHalves[1].sh, GeFromHalves[1].bit, GeFromHalves[1].bit);
    e.RLWIMI(R0, hi, GeFromHalves[2].sh, GeFromHalves[2].bit, GeFromHalves[2].bit);
    e.RLWIMI(R0, hi, GeFromHalves[3].sh, GeFromHalves[3].bit, GeFromHalves[3].bit);
    if (invert)
        e.XORIS(R0, R0, 0x000f);
    e.STW(R0, CPU, o.cpsr);
}

void Compiler::Media(u32 inst, u32 pc) {
    using MediaSwar::Op;
    const Op op = MediaSwar::Decode(inst);
    const u32 rn = Bits(inst, 16, 19), rd = Bits(inst, 12, 15), rm = Bits(inst, 0, 3);
    const u32 pin_save = pinned;
    // a = Rn, b = Rm (cached registers, or r4 / r5); d = Rd's cached register or r8 (Done stores it). Scratch:
    // r0, r7, r9-r12. Every sequence reads a and b before its one write of d (or checks the aliasing).
    const u32 a = op != Op::Uxtb16 ? Src(rn, pc, R4) : R4;
    const u32 b = Src(rm, pc, R5);
    const u32 d = Dst(rd, R8);
    const auto lanes = [this] { e.LoadImm(R12, MediaSwar::L); };
    switch (op) {
    case Op::Uadd8:
    case Op::Sadd8:
    case Op::Uqadd8:
        lanes();
        e.AND(R10, a, R12);
        e.AND(R11, b, R12);
        e.ADD(R10, R10, R11); // the low 7 bits summed: bit 7 = carry into it
        e.XOR(R11, a, b);
        e.AND(R9, R11, R10);
        e.AND(R7, a, b);
        e.OR(R9, R9, R7); // bit 7: carry out of the byte
        if (op == Op::Uqadd8) {
            e.ANDC(R9, R9, R12); // saturation mask: (m << 1) - (m >> 7)
            e.SRWI(R7, R9, 7);
            e.SLWI(R9, R9, 1);
            e.SUBF(R9, R7, R9);
            e.ANDC(R11, R11, R12);
            e.XOR(R10, R10, R11);
            e.OR(d, R10, R9);
            break;
        }
        if (op == Op::Sadd8)
            e.EQV(R9, R11, R9); // the 9-bit signed sum is >= 0
        e.ANDC(R11, R11, R12);
        e.XOR(d, R10, R11);
        EmitGeBytes(R9, false);
        break;
    case Op::Usub8:
    case Op::Ssub8:
    case Op::Uqsub8:
        lanes();
        e.ORC(R10, a, R12);
        e.AND(R11, b, R12);
        e.SUBF(R10, R11, R10); // bit 7 = no borrow into it
        e.XOR(R11, a, b);
        e.ANDC(R7, a, b);
        e.ANDC(R9, R10, R11);
        e.OR(R9, R9, R7); // bit 7: no borrow out of the byte
        if (op == Op::Uqsub8) {
            e.ANDC(R9, R9, R12);
            e.SRWI(R7, R9, 7);
            e.SLWI(R9, R9, 1);
            e.SUBF(R9, R7, R9);
            e.NOR(R11, R11, R12);
            e.XOR(R10, R10, R11);
            e.AND(d, R10, R9);
            break;
        }
        if (op == Op::Ssub8)
            e.XOR(R9, R9, R11); // the 9-bit signed difference is >= 0
        e.NOR(R11, R11, R12);
        e.XOR(d, R10, R11);
        EmitGeBytes(R9, false);
        break;
    case Op::Uhadd8:
        lanes();
        e.XOR(R10, a, b);
        e.SRWI(R10, R10, 1);
        e.AND(R10, R10, R12);
        e.AND(R11, a, b);
        e.ADD(d, R11, R10);
        break;
    case Op::Uhsub8:
        lanes();
        e.XOR(R10, a, b);
        e.SRWI(R10, R10, 1);
        e.AND(R10, R10, R12);
        e.ANDC(R11, b, a);
        e.ORC(R10, R10, R12);
        e.AND(R9, R11, R12);
        e.SUBF(R10, R9, R10);
        e.NOR(R11, R11, R12);
        e.XOR(d, R10, R11);
        break;
    case Op::Uadd16:
    case Op::Usub16: {
        const bool add = op == Op::Uadd16;
        e.RLWINM(R10, a, 0, 16, 31);
        e.RLWINM(R11, b, 0, 16, 31);
        if (add)
            e.ADD(R10, R10, R11);
        else
            e.SUBF(R10, R11, R10);
        e.SRWI(R11, a, 16);
        e.SRWI(R9, b, 16);
        if (add)
            e.ADD(R11, R11, R9);
        else
            e.SUBF(R11, R9, R11);
        EmitGeHalves(R10, R11, !add);
        e.RLWIMI(R10, R11, 16, 0, 15);
        e.MR(d, R10);
        break;
    }
    case Op::Sel: {
        using MediaSwar::GeToBytes;
        e.LWZ(R0, CPU, o.cpsr);
        e.RLWINM(R9, R0, GeToBytes[0].sh, GeToBytes[0].bit, GeToBytes[0].bit);
        for (int i = 1; i < 4; i++)
            e.RLWIMI(R9, R0, GeToBytes[i].sh, GeToBytes[i].bit, GeToBytes[i].bit);
        e.SLWI(R7, R9, 8);
        e.SUBF(R9, R9, R7); // x 255: the byte mask
        e.XOR(R10, a, b);
        e.AND(R10, R10, R9);
        e.XOR(d, b, R10);
        break;
    }
    case Op::Uxtb16:
    case Op::Uxtab16: {
        const u32 sh = (32 - Bits(inst, 10, 11) * 8) & 31;
        if (op == Op::Uxtab16) {
            e.RLWINM(R10, b, sh, 24, 31);
            e.ADD(R10, a, R10); // the low half is right
            e.RLWINM(R9, b, sh, 8, 15);
            e.RLWINM(R11, a, 0, 0, 15);
            e.ADD(d, R9, R11); // the high half (no carry from below)
            e.RLWIMI(d, R10, 0, 16, 31);
        } else if (d != b) {
            e.RLWINM(d, b, sh, 24, 31);
            e.RLWIMI(d, b, sh, 8, 15);
        } else {
            e.RLWINM(R0, b, sh, 8, 15);
            e.RLWINM(d, b, sh, 24, 31);
            e.OR(d, d, R0);
        }
        break;
    }
    case Op::Pkhbt: {
        const u32 imm = Bits(inst, 7, 11);
        const u32 top = 31 - (imm > 16 ? imm : 16);
        if (d == a && imm <= 16) {
            e.RLWIMI(d, b, imm, 0, 15);
        } else if (d == a && b != a) {
            e.RLWINM(d, d, 0, 16, 31);
            e.RLWIMI(d, b, imm, 0, 31 - imm);
        } else if (d == a) { // Rd = Rn = Rm, lsl > 16
            e.RLWINM(R10, b, imm, 0, top);
            e.RLWIMI(R10, a, 0, 16, 31);
            e.MR(d, R10);
        } else {
            e.RLWINM(d, b, imm, 0, top);
            e.RLWIMI(d, a, 0, 16, 31);
        }
        break;
    }
    case Op::Pkhtb: {
        const u32 imm = Bits(inst, 7, 11);
        const u32 sh = imm ? imm : 31; // asr #32 and #31 agree on the low half
        if (d == a) {
            if (sh <= 16) {
                e.RLWIMI(d, b, 32 - sh, 16, 31);
            } else {
                e.SRAWI(R0, b, sh);
                e.RLWIMI(d, R0, 0, 16, 31);
            }
        } else {
            if (sh <= 16)
                e.RLWINM(d, b, 32 - sh, 16, 31);
            else
                e.SRAWI(d, b, sh);
            e.RLWIMI(d, a, 0, 0, 15);
        }
        break;
    }
    case Op::None:
        break;
    }
    Done(rd, d);
    pinned = pin_save;
}

} // namespace ArmJitPPC
