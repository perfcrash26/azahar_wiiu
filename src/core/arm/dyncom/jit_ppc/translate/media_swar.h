// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// jitmedia (Exp7): the ARMv6 media instructions the JIT compiles natively (translate/media.cpp), as SWAR on
// 32-bit words. Each function is the emitted PowerPC sequence step by step (one line per instruction, the same
// rotate / mask constants), so the host test (wiiu/tests/host/core/media_swar_test.cpp) checks the math the JIT
// emits against plain ARM semantics on any host. No state, no core: pure header.
// GE flags: CPSR bits 19:16 (GE3..GE0). 8-bit ops leave a word with bit 7 of byte i = GE[i]; 16-bit ops a word
// with bit 16 = GE of the half.

#pragma once

#include <cstdint>

namespace ArmJitPPC::MediaSwar {

using u32 = std::uint32_t;
using s32 = std::int32_t;

constexpr u32 L = 0x7f7f7f7fu; // the low 7 bits of each byte (H = ~L: the top bits)

// --- the PowerPC rotate forms (bit numbers as in PowerPC: 0 = MSB) ---
constexpr u32 Rotl(u32 x, u32 n) {
    n &= 31;
    return n ? (x << n) | (x >> (32 - n)) : x;
}
constexpr u32 PpcMask(u32 mb, u32 me) {
    const u32 from = 0xffffffffu >> mb, to = 0xffffffffu << (31 - me);
    return mb <= me ? from & to : from | to;
}
constexpr u32 Rlwinm(u32 s, u32 sh, u32 mb, u32 me) {
    return Rotl(s, sh) & PpcMask(mb, me);
}
constexpr u32 Rlwimi(u32 a, u32 s, u32 sh, u32 mb, u32 me) {
    const u32 m = PpcMask(mb, me);
    return (Rotl(s, sh) & m) | (a & ~m);
}
constexpr u32 Srawi(u32 s, u32 sh) {
    return static_cast<u32>(static_cast<s32>(s) >> sh);
}

/// rlwimi rotate and PowerPC bit (mb = me) per GE bit
struct RotBit {
    u32 sh, bit;
};
/// 8-bit setters: bit 7 of byte i -> CPSR bit 16 + i
constexpr RotBit GeFromBytes[4] = {{9, 15}, {2, 14}, {27, 13}, {20, 12}};
/// 16-bit setters: bit 16 of the low half's sum -> GE0, GE1; of the high half's -> GE2, GE3
constexpr RotBit GeFromHalves[4] = {{0, 15}, {1, 14}, {2, 13}, {3, 12}};
/// sel: CPSR bit 16 + i -> bit 0 of byte i (rlwinm for GE0, rlwimi for the rest)
constexpr RotBit GeToBytes[4] = {{16, 31}, {23, 23}, {30, 15}, {5, 7}};

/// lwz cpsr; 4 x rlwimi; [xoris 0x000f]; stw
constexpr u32 GeWriteBytes(u32 cpsr, u32 m, bool invert) {
    for (const RotBit& r : GeFromBytes)
        cpsr = Rlwimi(cpsr, m, r.sh, r.bit, r.bit);
    return invert ? cpsr ^ 0x000f0000u : cpsr;
}
/// lo, hi: the half sums / differences with their carry / borrow at bit 16
constexpr u32 GeWriteHalves(u32 cpsr, u32 lo, u32 hi, bool invert) {
    cpsr = Rlwimi(cpsr, lo, GeFromHalves[0].sh, GeFromHalves[0].bit, GeFromHalves[0].bit);
    cpsr = Rlwimi(cpsr, lo, GeFromHalves[1].sh, GeFromHalves[1].bit, GeFromHalves[1].bit);
    cpsr = Rlwimi(cpsr, hi, GeFromHalves[2].sh, GeFromHalves[2].bit, GeFromHalves[2].bit);
    cpsr = Rlwimi(cpsr, hi, GeFromHalves[3].sh, GeFromHalves[3].bit, GeFromHalves[3].bit);
    return invert ? cpsr ^ 0x000f0000u : cpsr;
}

/// A result and the CPSR after it
struct Out {
    u32 d, cpsr;
};

// --- 8-bit lanes ---
constexpr Out Uadd8(u32 a, u32 b, u32 cpsr, bool sign = false) {
    u32 s = a & L;              // and r10, a, L
    const u32 t = b & L;        // and r11, b, L
    s = s + t;                  // add r10, r10, r11   (sum of the low 7 bits: bit 7 = carry into it)
    u32 x = a ^ b;              // xor r11, a, b
    u32 c = x & s;              // and r9, r11, r10
    const u32 ab = a & b;       // and r7, a, b
    c = c | ab;                 // or r9, r9, r7       (bit 7: carry out of the byte)
    if (sign)
        c = ~(x ^ c);           // eqv r9, r11, r9     (sadd8: the 9-bit sum's sign is clear)
    x = x & ~L;                 // andc r11, r11, L
    const u32 d = s ^ x;        // xor d, r10, r11
    return {d, GeWriteBytes(cpsr, c, false)};
}
constexpr Out Usub8(u32 a, u32 b, u32 cpsr, bool sign = false) {
    u32 s = a | ~L;             // orc r10, a, L
    const u32 t = b & L;        // and r11, b, L
    s = s - t;                  // subf r10, r11, r10  (bit 7 = no borrow into it)
    u32 x = a ^ b;              // xor r11, a, b
    const u32 anb = a & ~b;     // andc r7, a, b
    u32 g = s & ~x;             // andc r9, r10, r11
    g = g | anb;                // or r9, r9, r7       (bit 7: no borrow out of the byte)
    if (sign)
        g = g ^ x;              // xor r9, r9, r11     (ssub8: the 9-bit difference's sign is clear)
    x = ~(x | L);               // nor r11, r11, L
    const u32 d = s ^ x;        // xor d, r10, r11
    return {d, GeWriteBytes(cpsr, g, false)};
}
/// expand(m): bit 7 of each byte -> the whole byte (m & H first)
constexpr u32 ExpandTop(u32 m) {
    m = m & ~L;                 // andc r9, r9, L
    const u32 lo = m >> 7;      // srwi r7, r9, 7
    m = m << 1;                 // slwi r9, r9, 1
    return m - lo;              // subf r9, r7, r9     (0x100 - 0x01 per byte; byte 3 wraps mod 2^32)
}
constexpr u32 Uqadd8(u32 a, u32 b) {
    u32 s = a & L;              // and r10, a, L
    const u32 t = b & L;        // and r11, b, L
    s = s + t;                  // add r10, r10, r11
    u32 x = a ^ b;              // xor r11, a, b
    u32 c = x & s;              // and r9, r11, r10
    const u32 ab = a & b;       // and r7, a, b
    c = c | ab;                 // or r9, r9, r7
    const u32 m = ExpandTop(c); // 4
    x = x & ~L;                 // andc r11, r11, L
    s = s ^ x;                  // xor r10, r10, r11
    return s | m;               // or d, r10, r9
}
constexpr u32 Uqsub8(u32 a, u32 b) {
    u32 s = a | ~L;             // orc r10, a, L
    const u32 t = b & L;        // and r11, b, L
    s = s - t;                  // subf r10, r11, r10
    u32 x = a ^ b;              // xor r11, a, b
    const u32 anb = a & ~b;     // andc r7, a, b
    u32 g = s & ~x;             // andc r9, r10, r11
    g = g | anb;                // or r9, r9, r7
    const u32 m = ExpandTop(g); // 4
    x = ~(x | L);               // nor r11, r11, L
    s = s ^ x;                  // xor r10, r10, r11
    return s & m;               // and d, r10, r9
}
constexpr u32 Uhadd8(u32 a, u32 b) {
    u32 x = a ^ b;              // xor r10, a, b
    x = x >> 1;                 // srwi r10, r10, 1
    x = x & L;                  // and r10, r10, L
    const u32 ab = a & b;       // and r11, a, b
    return ab + x;              // add d, r11, r10
}
constexpr u32 Uhsub8(u32 a, u32 b) {
    u32 p = a ^ b;              // xor r10, a, b
    p = p >> 1;                 // srwi r10, r10, 1
    p = p & L;                  // and r10, r10, L     (P = (a ^ b) >> 1, per byte)
    u32 q = b & ~a;             // andc r11, b, a      (Q = ~a & b; a - b = (a ^ b) - 2Q)
    p = p | ~L;                 // orc r10, r10, L
    const u32 t = q & L;        // and r9, r11, L
    p = p - t;                  // subf r10, r9, r10
    q = ~(q | L);               // nor r11, r11, L     (P has bit 7 clear: (P ^ ~Q) & H = ~Q & H)
    return p ^ q;               // xor d, r10, r11
}

// --- 16-bit lanes ---
constexpr Out Uadd16(u32 a, u32 b, u32 cpsr) {
    u32 lo = Rlwinm(a, 0, 16, 31);   // rlwinm r10, a, 0, 16, 31
    const u32 blo = Rlwinm(b, 0, 16, 31); // rlwinm r11, b, 0, 16, 31
    lo = lo + blo;                   // add r10, r10, r11   (carry at bit 16)
    u32 hi = a >> 16;                // srwi r11, a, 16
    const u32 bhi = b >> 16;         // srwi r9, b, 16
    hi = hi + bhi;                   // add r11, r11, r9
    cpsr = GeWriteHalves(cpsr, lo, hi, false);
    return {Rlwimi(lo, hi, 16, 0, 15), cpsr}; // rlwimi r10, r11, 16, 0, 15; mr d, r10
}
constexpr Out Usub16(u32 a, u32 b, u32 cpsr) {
    u32 lo = Rlwinm(a, 0, 16, 31);   // rlwinm r10, a, 0, 16, 31
    const u32 blo = Rlwinm(b, 0, 16, 31); // rlwinm r11, b, 0, 16, 31
    lo = lo - blo;                   // subf r10, r11, r10  (borrow: bit 16 set)
    u32 hi = a >> 16;                // srwi r11, a, 16
    const u32 bhi = b >> 16;         // srwi r9, b, 16
    hi = hi - bhi;                   // subf r11, r9, r11
    cpsr = GeWriteHalves(cpsr, lo, hi, true);
    return {Rlwimi(lo, hi, 16, 0, 15), cpsr};
}

// --- selection, packing, extension ---
/// sel Rd, Rn(a), Rm(b): bytes of a where GE[i], else of b
constexpr u32 Sel(u32 a, u32 b, u32 cpsr) {
    u32 m = Rlwinm(cpsr, GeToBytes[0].sh, GeToBytes[0].bit, GeToBytes[0].bit); // rlwinm r9, r0, ...
    for (int i = 1; i < 4; i++)
        m = Rlwimi(m, cpsr, GeToBytes[i].sh, GeToBytes[i].bit, GeToBytes[i].bit); // rlwimi r9, r0, ...
    const u32 m8 = m << 8;      // slwi r7, r9, 8
    m = m8 - m;                 // subf r9, r9, r7     (x 255: 0x01 -> 0xff per byte; byte 3 wraps)
    u32 x = a ^ b;              // xor r10, a, b
    x = x & m;                  // and r10, r10, r9
    return b ^ x;               // xor d, b, r10
}
/// uxtb16 Rd, Rm, ror #rot (rot 0, 8, 16, 24)
constexpr u32 Uxtb16(u32 b, u32 rot) {
    const u32 sh = (32 - rot) & 31;
    const u32 d = Rlwinm(b, sh, 24, 31); // rlwinm d, b, sh, 24, 31
    return Rlwimi(d, b, sh, 8, 15);      // rlwimi d, b, sh, 8, 15
}
/// Rd = Rm (in place): rlwinm r0, b, sh, 8, 15; rlwinm d, b, sh, 24, 31; or d, d, r0
constexpr u32 Uxtb16InPlace(u32 b, u32 rot) {
    const u32 sh = (32 - rot) & 31;
    const u32 hi = Rlwinm(b, sh, 8, 15);
    const u32 lo = Rlwinm(b, sh, 24, 31);
    return lo | hi;
}
constexpr u32 Uxtab16(u32 a, u32 b, u32 rot) {
    const u32 sh = (32 - rot) & 31;
    u32 lo = Rlwinm(b, sh, 24, 31);  // rlwinm r10, b, sh, 24, 31
    lo = a + lo;                     // add r10, a, r10     (the low half is right)
    u32 hi = Rlwinm(b, sh, 8, 15);   // rlwinm r9, b, sh, 8, 15
    const u32 ahi = Rlwinm(a, 0, 0, 15); // rlwinm r11, a, 0, 0, 15
    hi = hi + ahi;                   // add r9, r9, r11     (the high half, no carry from below)
    return Rlwimi(hi, lo, 0, 16, 31); // rlwimi r9, r10, 0, 16, 31; mr d, r9
}
/// pkhbt Rd, Rn(a), Rm(b), lsl #imm (0-31). Rd distinct from Rn
constexpr u32 Pkhbt(u32 a, u32 b, u32 imm) {
    const u32 top = 31 - (imm > 16 ? imm : 16);
    const u32 d = Rlwinm(b, imm, 0, top); // rlwinm d, b, imm, 0, top
    return Rlwimi(d, a, 0, 16, 31);       // rlwimi d, a, 0, 16, 31
}
/// Rd = Rn: rlwimi d, b, imm, 0, 15 (imm <= 16); else rlwinm d, d, 0, 16, 31; rlwimi d, b, imm, 0, 31 - imm
constexpr u32 PkhbtInPlace(u32 a, u32 b, u32 imm) {
    if (imm <= 16)
        return Rlwimi(a, b, imm, 0, 15);
    return Rlwimi(Rlwinm(a, 0, 16, 31), b, imm, 0, 31 - imm);
}
/// pkhtb Rd, Rn(a), Rm(b), asr #imm (0 = 32). Rd distinct from Rn
constexpr u32 Pkhtb(u32 a, u32 b, u32 imm) {
    const u32 sh = imm ? imm : 31; // asr 32 and asr 31 agree on the low half
    const u32 d = sh <= 16 ? Rlwinm(b, 32 - sh, 16, 31) // rlwinm d, b, 32 - sh, 16, 31
                           : Srawi(b, sh);               // srawi d, b, sh
    return Rlwimi(d, a, 0, 0, 15);                       // rlwimi d, a, 0, 0, 15
}
/// Rd = Rn: rlwimi d, b, 32 - sh, 16, 31 (sh <= 16); else srawi r0, b, sh; rlwimi d, r0, 0, 16, 31
constexpr u32 PkhtbInPlace(u32 a, u32 b, u32 imm) {
    const u32 sh = imm ? imm : 31;
    if (sh <= 16)
        return Rlwimi(a, b, 32 - sh, 16, 31);
    return Rlwimi(a, Srawi(b, sh), 0, 16, 31);
}

// --- which instructions (ARM encodings; cond != 0xf checked by the caller) ---
enum class Op {
    None, Uadd8, Sadd8, Usub8, Ssub8, Uqadd8, Uqsub8, Uhadd8, Uhsub8, Uadd16, Usub16, Sel, Pkhbt, Pkhtb, Uxtb16,
    Uxtab16
};
/// The op, or None (not lowered: other media forms, a non-canonical SBO field, PC as Rd / Rn / Rm)
constexpr Op Decode(u32 inst) {
    const u32 rd = (inst >> 12) & 15, rn = (inst >> 16) & 15, rm = inst & 15;
    if ((inst & 0x0ff003f0u) == 0x06c00070u) { // UXTB16 (Rn = PC) / UXTAB16, bits 9:8 = 00
        if (rd == 15 || rm == 15)
            return Op::None;
        return rn == 15 ? Op::Uxtb16 : Op::Uxtab16;
    }
    if (rd == 15 || rn == 15 || rm == 15)
        return Op::None;
    if ((inst & 0x0ff00030u) == 0x06800010u) // PKHBT / PKHTB (bit 6)
        return (inst & 0x40) ? Op::Pkhtb : Op::Pkhbt;
    if ((inst & 0x0ff00ff0u) == 0x06800fb0u)
        return Op::Sel;
    if ((inst & 0x0f800f10u) != 0x06000f10u) // parallel add / subtract, bits 11:8 = 1111
        return Op::None;
    const u32 op1 = (inst >> 20) & 7, op2 = (inst >> 5) & 7;
    switch (op1 * 8 + op2) {
    case 5 * 8 + 4: return Op::Uadd8;
    case 5 * 8 + 7: return Op::Usub8;
    case 5 * 8 + 0: return Op::Uadd16;
    case 5 * 8 + 3: return Op::Usub16;
    case 1 * 8 + 4: return Op::Sadd8;
    case 1 * 8 + 7: return Op::Ssub8;
    case 6 * 8 + 4: return Op::Uqadd8;
    case 6 * 8 + 7: return Op::Uqsub8;
    case 7 * 8 + 4: return Op::Uhadd8;
    case 7 * 8 + 7: return Op::Uhsub8;
    default: return Op::None;
    }
}

} // namespace ArmJitPPC::MediaSwar
