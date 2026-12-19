// Copy of gxlab core/r700/isa.h at d1f0b22 (branch citra-i9), tested there (guests/3ds/i9/i9test.cpp): change it there, then copy (tabs to 4 spaces).
// R700 (GX2) shader microcode words: opcodes, selectors, encode / decode. Generic, no OS, no allocation.
// Words are host-order uint32; Put / Get store them as the GPU reads them (little-endian), on any host.
#pragma once
#include <cstdint>

namespace r700 {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;

// ---- ALU OP2 opcodes
enum Op2 : u16 {
    ADD = 0x00, MUL = 0x01, MUL_IEEE = 0x02, MAX = 0x03, MIN = 0x04, MAX_DX10 = 0x05, MIN_DX10 = 0x06,
    SETE = 0x08, SETGT = 0x09, SETGE = 0x0A, SETNE = 0x0B, SETE_DX10 = 0x0C, SETGT_DX10 = 0x0D, SETGE_DX10 = 0x0E, SETNE_DX10 = 0x0F,
    FRACT = 0x10, TRUNC = 0x11, CEIL = 0x12, RNDNE = 0x13, FLOOR = 0x14, MOVA = 0x15, MOVA_FLOOR = 0x16, MOVA_INT = 0x18, MOV = 0x19, NOP = 0x1A,
    PRED_SETGT_UINT = 0x1E, PRED_SETGE_UINT = 0x1F, PRED_SETE = 0x20, PRED_SETGT = 0x21, PRED_SETGE = 0x22, PRED_SETNE = 0x23,
    AND_INT = 0x30, OR_INT = 0x31, XOR_INT = 0x32, NOT_INT = 0x33, ADD_INT = 0x34, SUB_INT = 0x35, MAX_INT = 0x36, MIN_INT = 0x37,
    MAX_UINT = 0x38, MIN_UINT = 0x39, SETE_INT = 0x3A, SETGT_INT = 0x3B, SETGE_INT = 0x3C, SETNE_INT = 0x3D, SETGT_UINT = 0x3E, SETGE_UINT = 0x3F,
    PRED_SETE_INT = 0x42, PRED_SETGT_INT = 0x43, PRED_SETGE_INT = 0x44, PRED_SETNE_INT = 0x45, DOT4 = 0x50, DOT4_IEEE = 0x51,
    EXP_IEEE = 0x61, LOG_CLAMPED = 0x62, LOG_IEEE = 0x63, RECIP_CLAMPED = 0x64, RECIP_FF = 0x65, RECIP_IEEE = 0x66,
    RECIPSQRT_CLAMPED = 0x67, RECIPSQRT_FF = 0x68, RECIPSQRT_IEEE = 0x69, SQRT_IEEE = 0x6A, FLT_TO_INT = 0x6B, INT_TO_FLT = 0x6C, UINT_TO_FLT = 0x6D,
    ASHR_INT = 0x70, LSHR_INT = 0x71, LSHL_INT = 0x72, MULLO_INT = 0x73,
};
// ---- ALU OP3 opcodes; in an Op field they are stored as kOp3 | code
constexpr u16 kOp3 = 0x800;
enum Op3 : u16 {
    MULADD = kOp3 | 0x10, MULADD_IEEE = kOp3 | 0x14, CNDE = kOp3 | 0x18, CNDGT = kOp3 | 0x19, CNDGE = kOp3 | 0x1A,
    CNDE_INT = kOp3 | 0x1C, CNDGT_INT = kOp3 | 0x1D, CNDGE_INT = kOp3 | 0x1E,
};
inline bool IsOp3(u16 op) { return op & kOp3; }
// only the trans unit has these (shifts run in x-w too)
inline bool TransOnly(u16 op) { return (op >= 0x61 && op <= 0x6F) || (op >= 0x73 && op < 0x7A); }
inline int NumSrc(u16 op) {
    if (IsOp3(op)) return 3;
    if (op == NOP) return 0;
    if ((op >= FRACT && op <= MOV) || op == NOT_INT || (op >= EXP_IEEE && op <= UINT_TO_FLT)) return 1;
    return 2;
}

// ---- source selectors
enum Sel : u16 { SEL_KC0 = 128, SEL_KC1 = 160, SEL_0 = 248, SEL_1 = 249, SEL_1_INT = 250, SEL_M1_INT = 251, SEL_0_5 = 252, SEL_LIT = 253, SEL_PV = 254, SEL_PS = 255 };
inline bool IsGpr(u32 s) { return s < 128; }
inline bool IsKc(u32 s) { return s >= 128 && s < 192; }
inline bool IsConst(u32 s) { return IsKc(s) || (s >= SEL_0 && s <= SEL_LIT) || s >= 256; }

struct Src {
    u16 sel = SEL_0;
    u8 chan = 0, neg = 0, abs = 0, rel = 0;
};
struct Alu {
    u16 op = NOP;
    Src src[3];
    u8 dst = 0, dchan = 0, write = 0, drel = 0, omod = 0, clamp = 0;
    u8 execMask = 0, pred = 0, predSel = 0, indexMode = 0, bank = 0, last = 0;
};

inline void Encode(const Alu &a, u32 &w0, u32 &w1) {
    const Src none{0};
    const Src &s0 = a.src[0], &s1 = NumSrc(a.op) > 1 ? a.src[1] : none, &s2 = a.src[2];
    w0 = u32(s0.sel & 0x1FF) | u32(s0.rel) << 9 | u32(s0.chan) << 10 | u32(s0.neg) << 12 | u32(s1.sel & 0x1FF) << 13 | u32(s1.rel) << 22 |
         u32(s1.chan) << 23 | u32(s1.neg) << 25 | u32(a.indexMode) << 26 | u32(a.predSel) << 29 | u32(a.last) << 31;
    w1 = u32(a.bank) << 18 | u32(a.dst) << 21 | u32(a.drel) << 28 | u32(a.dchan) << 29 | u32(a.clamp) << 31;
    if (IsOp3(a.op))
        w1 |= u32(s2.sel & 0x1FF) | u32(s2.rel) << 9 | u32(s2.chan) << 10 | u32(s2.neg) << 12 | u32(a.op & 0x1F) << 13;
    else
        w1 |= u32(s0.abs) | u32(s1.abs) << 1 | u32(a.execMask) << 2 | u32(a.pred) << 3 | u32(a.write) << 4 | u32(a.omod) << 5 | u32(a.op & 0x7FF) << 7;
}
inline void Decode(u32 w0, u32 w1, Alu &a) {
    a = Alu();
    a.src[0] = {u16(w0 & 0x1FF), u8(w0 >> 10 & 3), u8(w0 >> 12 & 1), 0, u8(w0 >> 9 & 1)};
    a.src[1] = {u16(w0 >> 13 & 0x1FF), u8(w0 >> 23 & 3), u8(w0 >> 25 & 1), 0, u8(w0 >> 22 & 1)};
    a.indexMode = w0 >> 26 & 7; a.predSel = w0 >> 29 & 3; a.last = w0 >> 31;
    a.bank = w1 >> 18 & 7; a.dst = w1 >> 21 & 0x7F; a.drel = w1 >> 28 & 1; a.dchan = w1 >> 29 & 3; a.clamp = w1 >> 31;
    if (w1 >> 15 & 7) {
        a.op = kOp3 | (w1 >> 13 & 0x1F); a.write = 1;
        a.src[2] = {u16(w1 & 0x1FF), u8(w1 >> 10 & 3), u8(w1 >> 12 & 1), 0, u8(w1 >> 9 & 1)};
    } else {
        a.op = w1 >> 7 & 0x7FF; a.src[0].abs = w1 & 1; a.src[1].abs = w1 >> 1 & 1;
        a.execMask = w1 >> 2 & 1; a.pred = w1 >> 3 & 1; a.write = w1 >> 4 & 1; a.omod = w1 >> 5 & 3;
    }
}

// ---- control flow
enum Cf : u8 {
    CF_NOP = 0, CF_TEX = 1, CF_VTX = 2, CF_VTX_TC = 3, CF_LOOP_START = 4, CF_LOOP_END = 5, CF_LOOP_START_DX10 = 6, CF_LOOP_START_NO_AL = 7,
    CF_LOOP_CONTINUE = 8, CF_LOOP_BREAK = 9, CF_JUMP = 10, CF_PUSH = 11, CF_PUSH_ELSE = 12, CF_ELSE = 13, CF_POP = 14, CF_CALL = 18, CF_CALL_FS = 19,
    CF_EXPORT = 39, CF_EXPORT_DONE = 40,
};
enum CfAlu : u8 { CFA_ALU = 8, CFA_PUSH_BEFORE = 9, CFA_POP_AFTER = 10, CFA_POP2_AFTER = 11, CFA_CONTINUE = 13, CFA_BREAK = 14, CFA_ELSE_AFTER = 15 };
enum ExportType : u8 { EXP_PIXEL = 0, EXP_POS = 1, EXP_PARAM = 2 };

struct KcLock { u8 bank = 0, mode = 0, addr = 0; };  // mode 1 / 2: lines addr / addr, addr + 1 (16 vec4 each) of uniform block `bank`

inline void EncodeCf(u32 op, u32 addr, u32 pop, u32 count, u32 eop, u32 vpm, u32 barrier, u32 &w0, u32 &w1) {
    w0 = addr;
    w1 = (pop & 7) | (count & 7) << 10 | (count >> 3 & 1) << 19 | eop << 21 | vpm << 22 | op << 23 | barrier << 31;
}
inline void EncodeCfAlu(u32 op, u32 addr, u32 slots, const KcLock kc[2], u32 barrier, u32 &w0, u32 &w1) {
    w0 = (addr & 0x3FFFFF) | u32(kc[0].bank) << 22 | u32(kc[1].bank) << 26 | u32(kc[0].mode) << 30;
    w1 = kc[1].mode | u32(kc[0].addr) << 2 | u32(kc[1].addr) << 10 | (slots - 1) << 18 | op << 26 | barrier << 31;
}
inline void EncodeExport(u32 op, u32 type, u32 base, u32 gpr, const u8 sel[4], u32 burst, u32 eop, u32 barrier, u32 &w0, u32 &w1) {
    w0 = base | type << 13 | gpr << 15 | 3u << 30;
    w1 = sel[0] | u32(sel[1]) << 3 | u32(sel[2]) << 6 | u32(sel[3]) << 9 | (burst - 1) << 17 | eop << 21 | op << 23 | barrier << 31;
}

// ---- vertex fetch of a uniform block entry (vec4 index in a GPR channel), the form CafeGLSL emits
inline void EncodeUniformFetch(u32 buffer, u32 srcGpr, u32 srcChan, u32 dstGpr, u32 w[4]) {
    w[0] = 2u << 5 | buffer << 8 | srcGpr << 16 | srcChan << 24 | 16u << 26;  // FETCH, NO_INDEX_OFFSET
    w[1] = dstGpr | 0u << 9 | 1u << 12 | 2u << 15 | 3u << 18 | 1u << 21 | 35u << 22 | 2u << 28 | 1u << 30;  // 32_32_32_32_FLOAT
    w[2] = 1u << 19;  // MEGA_FETCH, offset 0
    w[3] = 0;
}

inline void Put(u8 *p, u32 v) { p[0] = u8(v); p[1] = u8(v >> 8); p[2] = u8(v >> 16); p[3] = u8(v >> 24); }
inline u32 Get(const u8 *p) { return u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24; }

// ---- read ports (bank swizzle): cycle in which source k of an instruction reads its GPR
constexpr u8 kVecCycle[6][3] = {{0, 1, 2}, {0, 2, 1}, {1, 2, 0}, {1, 0, 2}, {2, 0, 1}, {2, 1, 0}};
constexpr u8 kSclCycle[4][3] = {{2, 1, 0}, {1, 2, 2}, {2, 1, 2}, {2, 2, 1}};

}  // namespace r700
