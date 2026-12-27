// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// VFP data processing and moves: native fast paths, dyncom's routines otherwise

#include "core/arm/dyncom/jit_ppc/dyncom_bridge.h"
#include "core/arm/dyncom/jit_ppc/translate/compiler.h"
#include "core/arm/dyncom/jit_ppc/translate/vfp_rz.h"

namespace ArmJitPPC {

void Compiler::VfpFallback(std::initializer_list<u32*> from, u32 inst) {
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

bool Compiler::VfpCdpSupported(u32 inst) {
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

bool Compiler::VfpBitsSupported(u32 inst) {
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

void Compiler::VfpBits(u32 inst) {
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
    const auto op = [&] {
        e.LWZ(R4, CPU, sm);
        if (Bits(inst, 16, 19) == 0)
            e.RLWINM(R4, R4, 0, 1, 31); // VABS
        else
            e.XORIS(R4, R4, 0x8000); // VNEG
        e.STW(R4, CPU, sd);
    };
    if (g_vfp_rz && VfpRz::ScalarDest(d)) {
        op(); // vfprz: S0-S7 destination, scalar whatever LEN / STRIDE say (dyncom's bank rule)
        return;
    }
    e.LWZ(R4, CPU, o.fpscr);
    e.ANDIS_(R0, R4, 0x0037); // LEN, STRIDE
    u32* vector = e.BC(EQ, false);
    op();
    VfpFallback({vector}, inst);
}

bool Compiler::VfpFastSupported(u32 inst) {
    if ((inst >> 28) == 0xf || Bits(inst, 24, 27) != 0xe || Bit(inst, 4) || Bits(inst, 8, 11) != 10)
        return false;
    const u32 opc = (Bit(inst, 23) << 2) | (Bit(inst, 21) << 1) | Bit(inst, 20);
    return opc == 3 || opc == 2 || (opc == 4 && !Bit(inst, 6)); // VADD/VSUB, VMUL/VNMUL, VDIV
}

template <typename F>
void Compiler::VfpRounded(F op) {
    if (!g_vfp_rz) {
        op();
        return;
    }
    // the gate let only RMode 0 (nearest) or 3 (toward zero) through
    e.ANDIS_(R0, R4, 0x00c0);
    u32* nearest = e.BC(EQ, true);
    e.MTFSB1(31); // host RN = 01: toward zero (FI still set by the op)
    op();
    e.MTFSB0(31); // back to nearest
    u32* done = e.B();
    e.Bind(nearest);
    op();
    e.Bind(done);
}

u32* Compiler::VfpModeGate(bool scalar) {
    e.LWZ(R4, CPU, o.fpscr);
    e.RLWINM(R0, R4, 16, 24, 31); // VfpRz::ModeByte
    e.ANDI_(R0, R0, scalar ? VfpRz::MaskScalar : VfpRz::MaskVector);
    u32* nearest = e.BC(EQ, true);
    e.CMPLWI(0, R0, VfpRz::RzKey);
    u32* slow = e.BC(EQ, false);
    e.Bind(nearest);
    return slow;
}

void Compiler::VfpFast(u32 inst) {
    const u32 opc = (Bit(inst, 23) << 2) | (Bit(inst, 21) << 1) | Bit(inst, 20);
    const auto slot = [this](u32 s) { return o.extreg + static_cast<s32>(4 * s); };
    const s32 sd = slot((Bits(inst, 12, 15) << 1) | Bit(inst, 22));
    const s32 sn = slot((Bits(inst, 16, 19) << 1) | Bit(inst, 7));
    const s32 sm = slot((Bits(inst, 0, 3) << 1) | Bit(inst, 5));
    if (g_vfp_relaxed) {
        // vfprelaxed (G3): plain FPSCR -> the FPU result as it is (vector / rounding modes
        // still go to dyncom; vfprz: to the exact checked body, which takes toward zero)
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
        if (!g_vfp_rz) {
            VfpFallback({vector}, inst);
            return;
        }
        u32* done = e.B();
        e.Bind(vector);
        VfpFastChecked(inst);
        e.Bind(done);
        return;
    }
    VfpFastChecked(inst);
}

void Compiler::VfpFastChecked(u32 inst) {
    const u32 opc = (Bit(inst, 23) << 2) | (Bit(inst, 21) << 1) | Bit(inst, 20);
    const auto slot = [this](u32 s) { return o.extreg + static_cast<s32>(4 * s); };
    const u32 d_index = (Bits(inst, 12, 15) << 1) | Bit(inst, 22);
    const s32 sd = slot(d_index);
    const s32 sn = slot((Bits(inst, 16, 19) << 1) | Bit(inst, 7));
    const s32 sm = slot((Bits(inst, 0, 3) << 1) | Bit(inst, 5));
    u32* slow[4];
    if (g_vfp_rz) {
        slow[0] = VfpModeGate(VfpRz::ScalarDest(d_index));
    } else {
        e.LWZ(R4, CPU, o.fpscr);
        e.ANDIS_(R0, R4, 0x00f7); // LEN, STRIDE, RMode
        slow[0] = e.BC(EQ, false);
    }
    // exponent 1..254 (no zero, denormal, infinity or NaN); max_m1 253, or 252 for a result with vfprz
    const auto normal = [this](u32 reg, u32 max_m1 = 253) {
        e.RLWINM(R6, reg, 9, 24, 31);
        e.ADDI(R6, R6, -1);
        e.CMPLWI(0, R6, max_m1);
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
    VfpRounded([&] {
        if (opc == 4)
            e.FDIVS(3, 1, 2);
        else if (opc == 2)
            e.FMULS(3, 1, 2);
        else if (Bit(inst, 6))
            e.FSUBS(3, 1, 2);
        else
            e.FADDS(3, 1, 2);
    });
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
    slow[3] = normal(R8, VfpRz::MaxResultExpM1(g_vfp_rz)); // (vfprz: an RZ overflow is FLT_MAX)
    e.STW(R8, CPU, sd);
    e.CMPWI(0, R9, 0);
    u32* exact = e.BC(EQ, true);
    e.ORI(R4, R4, 0x10); // FPSCR_IXC
    e.STW(R4, CPU, o.fpscr);
    e.Bind(exact);
    VfpFallback({slow[0], slow[1], slow[2], slow[3], underflow}, inst);
    e.Bind(zero_done);
}

bool Compiler::VfpMlaSupported(u32 inst) {
    return (inst >> 28) != 0xf && (inst & 0x0fa00f10) == 0x0e000a00;
}

/// vfprelaxed (G3): rounded once, as dyncom's multiply_accumulate (fused PowerPC ops)
void Compiler::VfpMlaFused(u32 inst, s32 sd, s32 sn, s32 sm, bool neg_acc, bool neg_product) {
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
}

/// V1 (vmlahw, ARM's non-fused VMLA as on a real 3DS): p = fmuls(n, m) rounded, then the sum
/// rounded (negations exact: VMLS d - p, VNMLS p - d, VNMLA -(d + p) with an exact zero made +0).
/// A non-normal product or result: the slow path (a branch added to slow), inputs untouched.
u32* Compiler::VfpMlaHardware(s32 sd, s32 sn, s32 sm, bool neg_acc, bool neg_product, std::vector<u32*>& slow) {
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
    return e.B();
}

void Compiler::VfpMla(u32 inst) {
    const auto slot = [this](u32 s) { return o.extreg + static_cast<s32>(4 * s); };
    const s32 sd = slot((Bits(inst, 12, 15) << 1) | Bit(inst, 22));
    const s32 sn = slot((Bits(inst, 16, 19) << 1) | Bit(inst, 7));
    const s32 sm = slot((Bits(inst, 0, 3) << 1) | Bit(inst, 5));
    const bool neg_acc = Bit(inst, 20), neg_product = Bit(inst, 6);
    if (g_vfp_relaxed && g_vfp_relaxed_mla) {
        VfpMlaFused(inst, sd, sn, sm, neg_acc, neg_product);
        return;
    }
    std::vector<u32*> slow;
    // vfprz: toward zero too, and a bank-0 destination ignores LEN / STRIDE (not with vmlahw: RN only)
    const bool rz = g_vfp_rz && !g_vmla_hw;
    if (rz) {
        slow.push_back(VfpModeGate(VfpRz::ScalarDest((Bits(inst, 12, 15) << 1) | Bit(inst, 22))));
    } else {
        e.LWZ(R4, CPU, o.fpscr);
        e.ANDIS_(R0, R4, 0x00f7); // LEN, STRIDE, RMode
        slow.push_back(e.BC(EQ, false));
    }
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
    VfpRounded([&] { e.FMULS(3, 1, 2); });
    e.MFFS(4);
    e.STFD(4, R1, 80);
    e.STFS(3, R1, 88);
    e.LWZ(R8, R1, 88);
    e.RLWINM(R10, R8, 9, 24, 31);
    e.ADDI(R10, R10, -1);
    e.CMPLWI(0, R10, VfpRz::MaxResultExpM1(rz));
    slow.push_back(e.BC(GT, true)); // overflow or underflow (vfprz: or FLT_MAX)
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
        done3 = VfpMlaHardware(sd, sn, sm, neg_acc, neg_product, slow);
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

bool Compiler::VfpCvtSupported(u32 inst) {
    return (inst >> 28) != 0xf && (inst & 0x0fbf0f50) == 0x0eb80a40;
}

void Compiler::VfpCvt(u32 inst) {
    const s32 sd = o.extreg + static_cast<s32>(4 * ((Bits(inst, 12, 15) << 1) | Bit(inst, 22)));
    const s32 sm = o.extreg + static_cast<s32>(4 * ((Bits(inst, 0, 3) << 1) | Bit(inst, 5)));
    const bool is_signed = Bit(inst, 7);
    u32* slow;
    if (g_vfp_rz) {
        slow = VfpModeGate(true); // vfprz: nearest or toward zero (OP_SCALAR: LEN / STRIDE ignored)
    } else {
        e.LWZ(R4, CPU, o.fpscr);
        e.ANDIS_(R0, R4, 0x00c0); // RMode
        slow = e.BC(EQ, false);
    }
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
    VfpRounded([&] { e.FRSP(3, 3); });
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

bool Compiler::VfpCvtToIntSupported(u32 inst) {
    if ((inst >> 28) == 0xf)
        return false;
    // VCVT (toward zero); vfprz: VCVTR too (FPSCR rounding), native when that is toward zero
    return (inst & 0x0fbe0fd0) == 0x0ebc0ac0 || (g_vfp_rz && (inst & 0x0fbe0fd0) == 0x0ebc0a40);
}

void Compiler::VfpCvtToInt(u32 inst) {
    const s32 sd = o.extreg + static_cast<s32>(4 * ((Bits(inst, 12, 15) << 1) | Bit(inst, 22)));
    const s32 sm = o.extreg + static_cast<s32>(4 * ((Bits(inst, 0, 3) << 1) | Bit(inst, 5)));
    const bool is_signed = Bit(inst, 16);
    std::vector<u32*> slow;
    if (!Bit(inst, 7)) { // vfprz VCVTR: only under RMode = toward zero (dyncom's ftosiz is ftosi with RZ)
        e.LWZ(R4, CPU, o.fpscr);
        e.RLWINM(R0, R4, 10, 30, 31);
        e.CMPLWI(0, R0, 3);
        slow.push_back(e.BC(EQ, false));
    }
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

bool Compiler::VfpCmpSupported(u32 inst) {
    return (inst >> 28) != 0xf && (inst & 0x0fbe0f50) == 0x0eb40a40;
}

void Compiler::VfpCmp(u32 inst) {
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

bool Compiler::VfpDoubleSupported(u32 inst) {
    if ((inst >> 28) == 0xf)
        return false;
    return (inst & 0x0fb00f10) == 0x0e200b00 ||  // VMUL/VNMUL.F64
           (inst & 0x0fbf0ed0) == 0x0eb70ac0;    // VCVT.F64.F32 (cp 10) / VCVT.F32.F64 (cp 11)
}

void Compiler::VfpDouble(u32 inst) {
    // ExtReg holds a double as (low word, high word); the host's doubles are big-endian
    const auto single = [this](u32 v, u32 low) { return o.extreg + static_cast<s32>(4 * ((v << 1) | low)); };
    const auto dbl = [this](u32 v, u32 high) { return o.extreg + static_cast<s32>(8 * (v | (high << 4))); };
    // (hi, lo) a normal double or +-0, else the returned branch (to the slow path)
    const auto double_ok = [this](u32 hi, u32 lo) {
        e.RLWINM(R0, hi, 0, 1, 31);
        e.OR(R0, R0, lo, true);
        u32* zero = e.BC(EQ, true);
        e.RLWINM(R10, hi, 12, 21, 31);
        e.ADDI(R10, R10, -1);
        e.CMPLWI(0, R10, 2045);
        u32* bad = e.BC(GT, true);
        e.Bind(zero);
        return bad;
    };
    // FPSCR[FI] of the last operation (stored at r1+80 by the caller) -> IXC
    const auto inexact = [this] {
        e.LWZ(R5, R1, 84);
        e.RLWINM(R5, R5, 0, 14, 14, true);
        u32* exact = e.BC(EQ, true);
        e.ORI(R4, R4, 0x10); // FPSCR_IXC
        e.STW(R4, CPU, o.fpscr);
        e.Bind(exact);
    };
    // vfprz: toward zero too; the conversions are OP_SCALAR (LEN / STRIDE ignored), VMUL.F64 is not
    const bool scalar_op = (inst & 0x0fb00f10) != 0x0e200b00;
    u32* vector;
    if (g_vfp_rz) {
        vector = VfpModeGate(scalar_op);
    } else {
        e.LWZ(R4, CPU, o.fpscr);
        e.ANDIS_(R0, R4, 0x00f7); // LEN, STRIDE, RMode
        vector = e.BC(EQ, false);
    }

    if ((inst & 0x0fb00f10) == 0x0e200b00) { // VMUL/VNMUL.F64
        const s32 dd = dbl(Bits(inst, 12, 15), Bit(inst, 22));
        const s32 dn = dbl(Bits(inst, 16, 19), Bit(inst, 7));
        const s32 dm = dbl(Bits(inst, 0, 3), Bit(inst, 5));
        e.LWZ(R5, CPU, dn + 4);
        e.LWZ(R6, CPU, dn);
        u32* bad_n = double_ok(R5, R6);
        e.LWZ(R7, CPU, dm + 4);
        e.LWZ(R8, CPU, dm);
        u32* bad_m = double_ok(R7, R8);
        e.STW(R5, R1, 88);
        e.STW(R6, R1, 92);
        e.LFD(1, R1, 88);
        e.STW(R7, R1, 88);
        e.STW(R8, R1, 92);
        e.LFD(2, R1, 88);
        VfpRounded([&] { e.FMUL(3, 1, 2); });
        e.MFFS(4);
        e.STFD(4, R1, 80);
        e.STFD(3, R1, 88);
        e.LWZ(R9, R1, 88);
        e.LWZ(R10, R1, 92);
        // a zero product is exact only for a zero factor; else it underflowed (dyncom: UFC, FZ)
        e.RLWINM(R0, R9, 0, 1, 31);
        e.OR(R0, R0, R10, true);
        u32* nonzero = e.BC(EQ, false);
        e.RLWINM(R0, R5, 0, 1, 31);
        e.OR(R0, R0, R6, true);
        u32* zero1 = e.BC(EQ, true);
        e.RLWINM(R0, R7, 0, 1, 31);
        e.OR(R0, R0, R8, true);
        u32* zero2 = e.BC(EQ, true);
        u32* underflow = e.B();
        e.Bind(nonzero);
        e.RLWINM(R5, R9, 12, 21, 31); // exponent 2..2046
        e.ADDI(R5, R5, -2);
        e.CMPLWI(0, R5, g_vfp_rz ? 2043 : 2044); // (vfprz: an RZ overflow is DBL_MAX)
        u32* bad_result = e.BC(GT, true);
        e.Bind(zero1);
        e.Bind(zero2);
        if (Bit(inst, 6))
            e.XORIS(R9, R9, 0x8000); // VNMUL: dyncom negates the rounded product (symmetric)
        e.STW(R9, CPU, dd + 4);
        e.STW(R10, CPU, dd);
        inexact();
        VfpFallback({vector, bad_n, bad_m, underflow, bad_result}, inst);
        return;
    }
    if (!Bit(inst, 8)) { // VCVT.F64.F32 Dd, Sm: exact
        const s32 dd = dbl(Bits(inst, 12, 15), Bit(inst, 22));
        const s32 sm = single(Bits(inst, 0, 3), Bit(inst, 5));
        e.LWZ(R5, CPU, sm);
        e.RLWINM(R0, R5, 0, 1, 31, true);
        u32* zero = e.BC(EQ, true);
        e.RLWINM(R6, R5, 9, 24, 31); // exponent 1..254
        e.ADDI(R6, R6, -1);
        e.CMPLWI(0, R6, 253);
        u32* bad = e.BC(GT, true);
        e.Bind(zero);
        e.LFS(1, CPU, sm);
        e.STFD(1, R1, 88);
        e.LWZ(R9, R1, 88);
        e.LWZ(R10, R1, 92);
        e.STW(R9, CPU, dd + 4);
        e.STW(R10, CPU, dd);
        VfpFallback({vector, bad}, inst);
        return;
    }
    // VCVT.F32.F64 Sd, Dm: one rounding
    const s32 sd = single(Bits(inst, 12, 15), Bit(inst, 22));
    const s32 dm = dbl(Bits(inst, 0, 3), Bit(inst, 5));
    e.LWZ(R5, CPU, dm + 4);
    e.LWZ(R6, CPU, dm);
    u32* bad_m = double_ok(R5, R6);
    e.STW(R5, R1, 88);
    e.STW(R6, R1, 92);
    e.LFD(1, R1, 88);
    VfpRounded([&] { e.FRSP(3, 1); });
    e.MFFS(4);
    e.STFD(4, R1, 80);
    e.STFS(3, R1, 88);
    e.LWZ(R9, R1, 88);
    e.RLWINM(R0, R9, 0, 1, 31, true);
    u32* nonzero = e.BC(EQ, false);
    e.RLWINM(R0, R5, 0, 1, 31);
    e.OR(R0, R0, R6, true);
    u32* zero = e.BC(EQ, true); // +-0 in, +-0 out
    u32* underflow = e.B();
    e.Bind(nonzero);
    e.RLWINM(R7, R9, 9, 24, 31); // exponent 2..254
    e.ADDI(R7, R7, -2);
    e.CMPLWI(0, R7, g_vfp_rz ? 251 : 252); // (vfprz: an RZ overflow is FLT_MAX)
    u32* bad_result = e.BC(GT, true);
    e.Bind(zero);
    e.STW(R9, CPU, sd);
    inexact();
    VfpFallback({vector, bad_m, underflow, bad_result}, inst);
}

bool Compiler::VfpMoveSupported(u32 inst) {
    if ((inst >> 28) == 0xf)
        return false;
    if ((inst & 0x0fe00f7f) == 0x0e000a10)
        return Bits(inst, 12, 15) != 15;
    return (inst & 0x0fff0fff) == 0x0ef10a10;
}

void Compiler::VfpMove(u32 inst) {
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

} // namespace ArmJitPPC
