// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// A small 32-bit PowerPC (750 / Espresso) instruction emitter for the ARM JIT: only the
// instructions it uses. No isel, no 64-bit, no AltiVec on this core.

#pragma once

#include <cstdint>
#include <vector>

namespace ArmJitPPC {

using u32 = std::uint32_t;
using s32 = std::int32_t;

// GPRs (SysV / CafeOS ABI): r1 stack, r3-r10 args, r3 return, r0 and r11-r12 scratch, r14-r31 saved
enum Reg : u32 {
    R0 = 0, R1 = 1, R3 = 3, R4, R5, R6, R7, R8, R9, R10, R11, R12,
    R14 = 14, R15, R16, R17, R18, R19, R20, R21, R22, R23, R24, R25, R26, R27, R28, R29, R30, R31
};

// Condition register bits (cr0)
enum CrBit : u32 { LT = 0, GT = 1, EQ = 2, SO = 3 };

class Emitter {
public:
    explicit Emitter(u32* start) : base(start), p(start) {}

    u32* Ptr() const {
        return p;
    }
    u32 Size() const {
        return static_cast<u32>((p - base) * 4);
    }
    /// Moves the write position back to `to` (within what was emitted); Size still counts from
    /// the start, so a cache flush of [start, start + Size) covers everything written
    void Rewind(u32* to) {
        p = to;
    }
    void Emit(u32 insn) {
        *p++ = insn;
    }

    // --- integer arithmetic and logic ---
    void ADDI(u32 d, u32 a, s32 simm) { Emit(D(14, d, a, simm)); }
    void ADDIS(u32 d, u32 a, s32 simm) { Emit(D(15, d, a, simm)); }
    void LI(u32 d, s32 simm) { ADDI(d, 0, simm); }
    void LIS(u32 d, s32 simm) { ADDIS(d, 0, simm); }
    // Loads any 32-bit constant in one or two instructions
    void LoadImm(u32 d, u32 value) {
        const s32 s = static_cast<s32>(value);
        if (s >= -32768 && s <= 32767) {
            LI(d, s);
            return;
        }
        LIS(d, static_cast<s32>(static_cast<std::int16_t>(value >> 16)));
        if (value & 0xffff)
            ORI(d, d, value & 0xffff);
    }
    void ORI(u32 a, u32 s, u32 uimm) { Emit(D(24, s, a, uimm)); }
    // Floating point (jitvfast): f registers, single-precision arithmetic, FPSCR read
    void ANDIS_(u32 a, u32 s, u32 uimm) { Emit(D(29, s, a, uimm)); }
    void LFS(u32 f, u32 a, s32 off) { Emit(D(48, f, a, off)); }
    void LFD(u32 f, u32 a, s32 off) { Emit(D(50, f, a, off)); }
    void FSUB(u32 d, u32 a, u32 b) { Emit((63u << 26) | (d << 21) | (a << 16) | (b << 11) | (20u << 1)); }
    void FRSP(u32 d, u32 b) { Emit((63u << 26) | (d << 21) | (b << 11) | (12u << 1)); }
    void FCTIWZ(u32 d, u32 b) { Emit((63u << 26) | (d << 21) | (b << 11) | (15u << 1)); }
    void STFS(u32 f, u32 a, s32 off) { Emit(D(52, f, a, off)); }
    void STFD(u32 f, u32 a, s32 off) { Emit(D(54, f, a, off)); }
    void FADDS(u32 d, u32 a, u32 b) { Emit((59u << 26) | (d << 21) | (a << 16) | (b << 11) | (21u << 1)); }
    void FSUBS(u32 d, u32 a, u32 b) { Emit((59u << 26) | (d << 21) | (a << 16) | (b << 11) | (20u << 1)); }
    // A-form single fused ops: d = +-(a * c +- b), one rounding
    void FMA4(u32 xo, u32 d, u32 a, u32 c, u32 b) { Emit((59u << 26) | (d << 21) | (a << 16) | (b << 11) | (c << 6) | (xo << 1)); }
    void FMADDS(u32 d, u32 a, u32 c, u32 b) { FMA4(29, d, a, c, b); }
    void FMSUBS(u32 d, u32 a, u32 c, u32 b) { FMA4(28, d, a, c, b); }
    void FNMADDS(u32 d, u32 a, u32 c, u32 b) { FMA4(31, d, a, c, b); }
    void FNMSUBS(u32 d, u32 a, u32 c, u32 b) { FMA4(30, d, a, c, b); }
    void FNEG(u32 d, u32 b) { Emit((63u << 26) | (d << 21) | (b << 11) | (40u << 1)); }
    void FMULS(u32 d, u32 a, u32 c) { Emit((59u << 26) | (d << 21) | (a << 16) | (c << 6) | (25u << 1)); }
    void FMUL(u32 d, u32 a, u32 c) { Emit((63u << 26) | (d << 21) | (a << 16) | (c << 6) | (25u << 1)); }
    void FDIVS(u32 d, u32 a, u32 b) { Emit((59u << 26) | (d << 21) | (a << 16) | (b << 11) | (18u << 1)); }
    void MFFS(u32 d) { Emit((63u << 26) | (d << 21) | (583u << 1)); }
    // FPSCR bit crb set / cleared (bit 31 = RN low bit: 00 nearest, 01 toward zero)
    void MTFSB0(u32 crb) { Emit((63u << 26) | (crb << 21) | (70u << 1)); }
    void MTFSB1(u32 crb) { Emit((63u << 26) | (crb << 21) | (38u << 1)); }
    void FCMPU(u32 crf, u32 a, u32 b) { Emit((63u << 26) | (crf << 23) | (a << 16) | (b << 11)); }
    void ORIS(u32 a, u32 s, u32 uimm) { Emit(D(25, s, a, uimm)); }
    void XORI(u32 a, u32 s, u32 uimm) { Emit(D(26, s, a, uimm)); }
    void XORIS(u32 a, u32 s, u32 uimm) { Emit(D(27, s, a, uimm)); }
    void ANDI_(u32 a, u32 s, u32 uimm) { Emit(D(28, s, a, uimm)); }
    void ADDIC(u32 d, u32 a, s32 simm) { Emit(D(12, d, a, simm)); }
    void ADD(u32 d, u32 a, u32 b, bool rc = false) { Emit(X(31, d, a, b, 266, rc)); }
    void ADDC(u32 d, u32 a, u32 b, bool rc = false) { Emit(X(31, d, a, b, 10, rc)); }
    void ADDE(u32 d, u32 a, u32 b, bool rc = false) { Emit(X(31, d, a, b, 138, rc)); }
    void ADDZE(u32 d, u32 a) { Emit(X(31, d, a, 0, 202, false)); }
    void ADDO(u32 d, u32 a, u32 b) { Emit(X(31, d, a, b, 266 | 512, false)); }
    void SUBF(u32 d, u32 a, u32 b, bool rc = false) { Emit(X(31, d, a, b, 40, rc)); }  // d = b - a
    void SUBFC(u32 d, u32 a, u32 b, bool rc = false) { Emit(X(31, d, a, b, 8, rc)); }  // carry = no borrow
    void SUBFE(u32 d, u32 a, u32 b, bool rc = false) { Emit(X(31, d, a, b, 136, rc)); }
    void NEG(u32 d, u32 a) { Emit(X(31, d, a, 0, 104, false)); }
    void MULLW(u32 d, u32 a, u32 b) { Emit(X(31, d, a, b, 235, false)); }
    void MULHW(u32 d, u32 a, u32 b) { Emit(X(31, d, a, b, 75, false)); }
    void MULHWU(u32 d, u32 a, u32 b) { Emit(X(31, d, a, b, 11, false)); }
    void AND(u32 a, u32 s, u32 b, bool rc = false) { Emit(X(31, s, a, b, 28, rc)); }
    void ANDC(u32 a, u32 s, u32 b, bool rc = false) { Emit(X(31, s, a, b, 60, rc)); }
    void OR(u32 a, u32 s, u32 b, bool rc = false) { Emit(X(31, s, a, b, 444, rc)); }
    void XOR(u32 a, u32 s, u32 b, bool rc = false) { Emit(X(31, s, a, b, 316, rc)); }
    void NOR(u32 a, u32 s, u32 b, bool rc = false) { Emit(X(31, s, a, b, 124, rc)); }
    void ORC(u32 a, u32 s, u32 b) { Emit(X(31, s, a, b, 412, false)); } // a = s | ~b
    void EQV(u32 a, u32 s, u32 b) { Emit(X(31, s, a, b, 284, false)); } // a = ~(s ^ b)
    void MR(u32 a, u32 s) { OR(a, s, s); }
    void NOT(u32 a, u32 s) { NOR(a, s, s); }
    void SLW(u32 a, u32 s, u32 b) { Emit(X(31, s, a, b, 24, false)); }
    void SRW(u32 a, u32 s, u32 b) { Emit(X(31, s, a, b, 536, false)); }
    void SRAW(u32 a, u32 s, u32 b) { Emit(X(31, s, a, b, 792, false)); }
    void SRAWI(u32 a, u32 s, u32 sh) { Emit(X(31, s, a, sh, 824, false)); }
    void CNTLZW(u32 a, u32 s) { Emit(X(31, s, a, 0, 26, false)); }
    void EXTSB(u32 a, u32 s) { Emit(X(31, s, a, 0, 954, false)); }
    void EXTSH(u32 a, u32 s) { Emit(X(31, s, a, 0, 922, false)); }
    void RLWINM(u32 a, u32 s, u32 sh, u32 mb, u32 me, bool rc = false) {
        Emit((21u << 26) | (s << 21) | (a << 16) | (sh << 11) | (mb << 6) | (me << 1) | rc);
    }
    void RLWNM(u32 a, u32 s, u32 b, u32 mb, u32 me) {
        Emit((23u << 26) | (s << 21) | (a << 16) | (b << 11) | (mb << 6) | (me << 1));
    }
    void RLWIMI(u32 a, u32 s, u32 sh, u32 mb, u32 me) {
        Emit((20u << 26) | (s << 21) | (a << 16) | (sh << 11) | (mb << 6) | (me << 1));
    }
    void SLWI(u32 a, u32 s, u32 n) { RLWINM(a, s, n, 0, 31 - n); }
    void SRWI(u32 a, u32 s, u32 n) { RLWINM(a, s, (32 - n) & 31, n, 31); }
    void ROTRWI(u32 a, u32 s, u32 n) { RLWINM(a, s, (32 - n) & 31, 0, 31); }

    // --- compare ---
    void CMPW(u32 cr, u32 a, u32 b) { Emit((31u << 26) | (cr << 23) | (a << 16) | (b << 11)); }
    void CMPLW(u32 cr, u32 a, u32 b) { Emit((31u << 26) | (cr << 23) | (a << 16) | (b << 11) | (32 << 1)); }
    void CMPWI(u32 cr, u32 a, s32 simm) { Emit((11u << 26) | (cr << 23) | (a << 16) | (simm & 0xffff)); }
    void CMPLWI(u32 cr, u32 a, u32 uimm) { Emit((10u << 26) | (cr << 23) | (a << 16) | (uimm & 0xffff)); }

    // --- load / store ---
    void LWZ(u32 d, u32 a, s32 off) { Emit(D(32, d, a, off)); }
    void LBZ(u32 d, u32 a, s32 off) { Emit(D(34, d, a, off)); }
    void LHZ(u32 d, u32 a, s32 off) { Emit(D(40, d, a, off)); }
    void STW(u32 s, u32 a, s32 off) { Emit(D(36, s, a, off)); }
    void STB(u32 s, u32 a, s32 off) { Emit(D(38, s, a, off)); }
    void STH(u32 s, u32 a, s32 off) { Emit(D(44, s, a, off)); }
    void STWU(u32 s, u32 a, s32 off) { Emit(D(37, s, a, off)); }
    void LBZX(u32 d, u32 a, u32 b) { Emit(X(31, d, a, b, 87, false)); }
    void STBX(u32 s, u32 a, u32 b) { Emit(X(31, s, a, b, 215, false)); }
    void LWBRX(u32 d, u32 a, u32 b) { Emit(X(31, d, a, b, 534, false)); }
    void STWBRX(u32 s, u32 a, u32 b) { Emit(X(31, s, a, b, 662, false)); }
    void LHBRX(u32 d, u32 a, u32 b) { Emit(X(31, d, a, b, 790, false)); }
    void STHBRX(u32 s, u32 a, u32 b) { Emit(X(31, s, a, b, 918, false)); }
    void LWZX(u32 d, u32 a, u32 b) { Emit(X(31, d, a, b, 23, false)); }
    void STWX(u32 s, u32 a, u32 b) { Emit(X(31, s, a, b, 151, false)); }

    // --- special registers ---
    void MFLR(u32 d) { Emit((31u << 26) | (d << 21) | (8u << 16) | (339u << 1)); }
    void MTLR(u32 s) { Emit((31u << 26) | (s << 21) | (8u << 16) | (467u << 1)); }
    void MTCTR(u32 s) { Emit((31u << 26) | (s << 21) | (9u << 16) | (467u << 1)); }
    void MFCR(u32 d) { Emit((31u << 26) | (d << 21) | (19u << 1)); }
    void MFXER(u32 d) { Emit((31u << 26) | (d << 21) | (1u << 16) | (339u << 1)); }
    void MTXER(u32 s) { Emit((31u << 26) | (s << 21) | (1u << 16) | (467u << 1)); }
    // mtcrf: CR fields selected by fxm (0x80 = cr0 ... 0x01 = cr7) from s
    void MTCRF(u32 fxm, u32 s) { Emit((31u << 26) | (s << 21) | ((fxm & 0xff) << 12) | (144u << 1)); }

    // --- condition register logic (bit numbers 0-31: 4 * field + LT/GT/EQ/SO) ---
    void CRL(u32 xo, u32 bt, u32 ba, u32 bb) { Emit((19u << 26) | (bt << 21) | (ba << 16) | (bb << 11) | (xo << 1)); }
    void CRAND(u32 bt, u32 ba, u32 bb) { CRL(257, bt, ba, bb); }
    void CRANDC(u32 bt, u32 ba, u32 bb) { CRL(129, bt, ba, bb); } // ba & ~bb
    void CREQV(u32 bt, u32 ba, u32 bb) { CRL(289, bt, ba, bb); }
    void CRNOR(u32 bt, u32 ba, u32 bb) { CRL(33, bt, ba, bb); }
    void CROR(u32 bt, u32 ba, u32 bb) { CRL(449, bt, ba, bb); }
    void CRXOR(u32 bt, u32 ba, u32 bb) { CRL(193, bt, ba, bb); }

    // --- carry / overflow forms (OE = 1: XER[OV] written, SO sticky) ---
    void ADDIC_(u32 d, u32 a, s32 simm) { Emit(D(13, d, a, simm)); } // addic. (cr0 from the result)
    void SUBFIC(u32 d, u32 a, s32 simm) { Emit(D(8, d, a, simm)); }  // d = simm - a, CA
    void ADDCO(u32 d, u32 a, u32 b) { Emit(X(31, d, a, b, 10 | 512, false)); }
    void ADDEO(u32 d, u32 a, u32 b) { Emit(X(31, d, a, b, 138 | 512, false)); }
    void SUBFCO(u32 d, u32 a, u32 b) { Emit(X(31, d, a, b, 8 | 512, false)); }   // d = b - a
    void SUBFEO(u32 d, u32 a, u32 b) { Emit(X(31, d, a, b, 136 | 512, false)); } // d = ~a + b + CA

    // --- branches ---
    void BLR() { Emit(0x4e800020); }
    void BCTR() { Emit(0x4e800420); }
    void BCTRL() { Emit(0x4e800421); }
    // Calls an absolute address (in range or not) through CTR; clobbers r12
    void CallAbs(const void* target) {
        LoadImm(R12, static_cast<u32>(reinterpret_cast<std::uintptr_t>(target)));
        MTCTR(R12);
        BCTRL();
    }
    // Forward branches: emit, then Bind() the returned slot once the target is known
    u32* B() {
        u32* at = p;
        Emit(0x48000000);
        return at;
    }
    // bc: branch if cr0 bit is set (true) or clear (false)
    u32* BC(CrBit bit, bool if_set, u32 cr = 0) {
        u32* at = p;
        const u32 bo = if_set ? 12 : 4;
        Emit((16u << 26) | (bo << 21) | ((cr * 4 + bit) << 16));
        return at;
    }
    void Bind(u32* branch) {
        Bind(branch, p);
    }
    static void Bind(u32* branch, const u32* target) {
        const s32 disp = static_cast<s32>(reinterpret_cast<std::intptr_t>(target) -
                                          reinterpret_cast<std::intptr_t>(branch));
        if ((*branch >> 26) == 18)
            *branch = (*branch & 0xfc000003) | (disp & 0x03fffffc);
        else
            *branch = (*branch & 0xffff0003) | (disp & 0xfffc);
    }

private:
    static u32 D(u32 op, u32 d, u32 a, s32 imm) {
        return (op << 26) | (d << 21) | (a << 16) | (static_cast<u32>(imm) & 0xffff);
    }
    static u32 X(u32 op, u32 d, u32 a, u32 b, u32 xo, bool rc) {
        return (op << 26) | (d << 21) | (a << 16) | (b << 11) | (xo << 1) | (rc ? 1 : 0);
    }

    u32* base;
    u32* p;
};

} // namespace ArmJitPPC
