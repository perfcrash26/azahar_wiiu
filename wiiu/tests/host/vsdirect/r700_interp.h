// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// R700 vertex microcode interpreter (test reference for the direct GX2 vertex compiler, r700/).
// From gxlab core / guests/3ds/i9 at d1f0b22 (branch citra-i9), where these tests were written; test-only code.

// Small R700 vertex program interpreter for host tests (one vertex). Header only. Not a timing or a rules model: the
// rules are scan.h's job. Anything it does not know stops the run with an error text.
#pragma once
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "video_core/renderer_gx2/vertex/gx2_direct/r700/isa.h"

namespace r700 {

// MULADD as the console computes it, read from 256 rows of MULADD and MULADD_IEEE (gxlab i9kit, 2026-12-16; all 512 results equal):
// - the product keeps 26 bits, the rest is cut; the sum is rounded to nearest, halves to even, and knows if something was cut;
// - subtraction with exponents 0 or 1 apart: the bit shifted out of the smaller operand, and a smaller product's cut bits, are lost.
// Programs that differ only in MUL + ADD against MULADD differ in as many values as on the console within 3 %, so a detail may be missing.
inline u32 MaddConsole(u32 a, u32 b, u32 c, bool dx9) {
    const auto F = [](u32 v) { float f; std::memcpy(&f, &v, 4); return f; };
    const auto Z = [](u32 v) { return v & 0x7F800000 ? v : v & 0x80000000; };
    const auto U = [&](float f) { u32 v; std::memcpy(&v, &f, 4); return Z(v); };
    a = Z(a); b = Z(b); c = Z(c);
    const u32 ea = a >> 23 & 0xFF, eb = b >> 23 & 0xFF, ec = c >> 23 & 0xFF;
    if (dx9 && (!ea || !eb)) return U(0.f + F(c));
    if (ea == 0xFF || eb == 0xFF || ec == 0xFF || !ea || !eb) return U(F(a) * F(b) + F(c));
    const uint64_t p = uint64_t((a & 0x7FFFFF) | 0x800000) * ((b & 0x7FFFFF) | 0x800000);
    const int cut = p >> 47 ? 22 : 21;
    const bool sp = (a ^ b) >> 31, sc = c >> 31, sub = sp != sc && ec;
    int e = int(ea + eb) - 127 + (cut == 22), tail = p & ((1ull << cut) - 1) ? 1 : 0;
    uint64_t big = p >> cut << 34, small = ec ? uint64_t((c & 0x7FFFFF) | 0x800000) << 36 : 0;  // leading bit 59
    int d = e - int(ec);
    bool sign = sp;
    if (ec && (d < 0 || (!d && small > big))) {
        std::swap(big, small);
        d = -d; e = int(ec); sign = sc;
        if (sub) tail = d < 2 ? 0 : -tail;
    }
    if (ec) {
        const uint64_t out = d > 62 ? small : small & ((1ull << d) - 1);
        small = d > 62 ? 0 : small >> d;
        if (sub && d == 1) small &= ~((1ull << 34) - 1);
        else if (out) small |= 1;
    }
    const uint64_t r = sub ? big - small : big + small;
    if (!r) return 0;
    int top = 63;
    while (!(r >> top & 1)) top--;
    e += top - 59;
    uint64_t m = top <= 23 ? r << (23 - top) : r >> (top - 23);
    if (top > 23) {
        const uint64_t half = 1ull << (top - 24), rest = r & (2 * half - 1);
        m += rest > half || (rest == half && (tail > 0 || (!tail && (m & 1))));
        if (m >> 24) { m >>= 1; e++; }
    }
    const u32 s = sign ? 0x80000000u : 0;
    return e <= 0 ? s : e >= 255 ? s | 0x7F800000 : s | u32(e) << 23 | u32(m & 0x7FFFFF);
}

struct Vm {
    u32 gpr[128][4] = {};
    const u32 *block[16] = {};   // uniform blocks as the shader reads them
    u32 blockVec4[16] = {};
    u32 fetchBase = 128;         // fetch buffer id of uniform block 0
    bool flush = false;          // denormal inputs and results of arithmetic operations become 0
    int mad = 0;                 // MULADD: 0 product rounded, 1 one rounding at the end, 2 as the console (MaddConsole)
    int cfRule = 0;              // variants for tests against console results (i9test replay=): see pop and LOOP_BREAK
    float (*rcp)(float) = nullptr;
    u32 pos[4] = {}, param[32][4] = {};
    u32 paramMask = 0;
    bool posDone = false;
    char err[160] = "";
    u32 aluGroups = 0;           // executed
    std::vector<u32> *cfRuns = nullptr;  // how often each CF instruction ran (ALU / fetch: for an active vertex)

    bool Run(const u8 *code, u32 size);

private:
    static float F(u32 v) { float f; std::memcpy(&f, &v, 4); return f; }
    static u32 U(float f) { u32 v; std::memcpy(&v, &f, 4); return v; }
    float In(u32 v) const { if (flush && !(v & 0x7F800000)) v &= 0x80000000; return F(v); }
    u32 Out(float f) const { u32 v = U(f); if (flush && !(v & 0x7F800000)) v &= 0x80000000; return v; }
    bool Err(const char *what, u32 x) { std::snprintf(err, sizeof err, "%s 0x%x", what, x); return false; }
};

inline bool Vm::Run(const u8 *code, u32 size) {
    const u32 nq = size / 8;
    const auto W = [&](u32 q, u32 k) { return Get(code + 8 * q + 4 * k); };
    struct LoopState { u32 depth; bool active; };
    std::vector<bool> stack;
    std::vector<LoopState> loops;
    bool active = true, broken = false;
    u32 pv[4] = {}, ps = 0;
    const auto pop = [&](u32 n) {
        for (; n; n--) {
            if (stack.empty()) return false;
            active = stack.back() && (!broken || cfRule == 1);
            stack.pop_back();
        }
        return true;
    };
    for (u32 pc = 0, steps = 0;;) {
        if (pc >= nq) return Err("CF out of range", pc);
        if (++steps > 200000) return Err("endless program", pc);
        const u32 w0 = W(pc, 0), w1 = W(pc, 1);
        if (cfRuns && (active || ((w1 >> 26 & 15) < 8 && (w1 >> 23 & 0x7F) > CF_VTX_TC))) { if (cfRuns->size() < nq) cfRuns->resize(nq); (*cfRuns)[pc]++; }
        if ((w1 >> 26 & 15) >= 8) {
            const u32 type = w1 >> 26 & 15;
            if (type == CFA_PUSH_BEFORE) stack.push_back(active);
            else if (type != CFA_ALU && type != CFA_POP_AFTER && type != CFA_POP2_AFTER && type != CFA_BREAK) return Err("ALU clause type", type);
            const u32 kbank[2] = {w0 >> 22 & 15, w0 >> 26 & 15}, kmode[2] = {w0 >> 30, w1 & 3}, kaddr[2] = {w1 >> 2 & 0xFF, w1 >> 10 & 0xFF};
            u32 s = w0 & 0x3FFFFF;
            const u32 end = s + (w1 >> 18 & 0x7F) + 1;
            if (end > nq) return Err("clause out of range", pc);
            bool pvSeen[5] = {}, clauseActive = active;
            while (s < end) {
                Alu g[5];
                bool has[5] = {};
                int lit = -1;
                for (int n = 0;; n++) {
                    if (n == 5 || s >= end) return Err("group has no end", s);
                    Alu a;
                    Decode(W(s, 0), W(s, 1), a);
                    s++;
                    // slot: the channel's, or trans when it is taken / the opcode needs it
                    int slot = a.dchan;
                    if (TransOnly(a.op) || has[slot]) slot = 4;
                    if (has[slot]) return Err("slot twice", s);
                    has[slot] = true;
                    g[slot] = a;
                    for (int k = 0; k < NumSrc(a.op); k++)
                        if (a.src[k].sel == SEL_LIT && a.src[k].chan > lit) lit = a.src[k].chan;
                    if (a.last) break;
                }
                const u32 litAt = s;
                if (lit >= 0) s += lit >= 2 ? 2 : 1;
                aluGroups++;
                u32 res[5] = {};

                float dot = 0;
                for (int sl = 0; sl < 5; sl++) {
                    if (!has[sl]) continue;
                    const Alu &a = g[sl];
                    u32 v[3] = {};
                    for (int k = 0; k < NumSrc(a.op); k++) {
                        const Src &r = a.src[k];
                        if (r.rel) return Err("relative operand", s);
                        if (r.sel < 128) v[k] = gpr[r.sel][r.chan];
                        else if (r.sel < 192) {
                            const int b = r.sel >= 160;
                            const u32 i = r.sel - (b ? 160 : 128);
                            if (i >= 16 * (kmode[b] >= 2 ? 2 : kmode[b])) return Err("constant outside the clause's window", r.sel);
                            const u32 at = kaddr[b] * 16 + i;
                            if (!block[kbank[b]] || at >= blockVec4[kbank[b]]) return Err("uniform out of range", at);
                            v[k] = block[kbank[b]][at * 4 + r.chan];
                        } else switch (r.sel) {
                        case SEL_0: v[k] = 0; break;
                        case SEL_1: v[k] = 0x3F800000; break;
                        case SEL_1_INT: v[k] = 1; break;
                        case SEL_M1_INT: v[k] = 0xFFFFFFFF; break;
                        case SEL_0_5: v[k] = 0x3F000000; break;
                        case SEL_LIT: v[k] = W(litAt + r.chan / 2, r.chan & 1); break;
                        case SEL_PV: if (!pvSeen[r.chan]) return Err("PV of an empty slot", s); v[k] = pv[r.chan]; break;
                        case SEL_PS: if (!pvSeen[4]) return Err("PS of an empty slot", s); v[k] = ps; break;
                        default: return Err("operand", r.sel);
                        }
                        if (r.abs) v[k] &= 0x7FFFFFFF;
                        if (r.neg) v[k] ^= 0x80000000;
                    }
                    const float x = In(v[0]), y = In(v[1]), z = In(v[2]);
                    const int32_t ix = int32_t(v[0]), iy = int32_t(v[1]);
                    const auto t = [](bool c) { return c ? 0x3F800000u : 0u; };
                    const auto m = [](bool c) { return c ? 0xFFFFFFFFu : 0u; };
                    u32 o = 0;
                    int pr = -1;
                    bool isFloat = true;
                    const auto mulz = [&](float p, float q) { return p == 0 || q == 0 ? 0.f : p * q; };
                    switch (a.op) {
                    case NOP: break;
                    case ADD: o = Out(x + y); break;
                    case MUL: o = Out(mulz(x, y)); break;
                    case MUL_IEEE: o = Out(x * y); break;
                    case MAX: o = Out(x >= y ? x : y); break;
                    case MIN: o = Out(x < y ? x : y); break;
                    case MAX_DX10: o = Out(std::isnan(x) ? y : std::isnan(y) ? x : x >= y ? x : y); break;
                    case MIN_DX10: o = Out(std::isnan(x) ? y : std::isnan(y) ? x : x < y ? x : y); break;
                    case SETE: o = t(x == y); break;
                    case SETGT: o = t(x > y); break;
                    case SETGE: o = t(x >= y); break;
                    case SETNE: o = t(x != y); break;
                    case SETE_DX10: o = m(x == y); isFloat = false; break;
                    case SETGT_DX10: o = m(x > y); isFloat = false; break;
                    case SETGE_DX10: o = m(x >= y); isFloat = false; break;
                    case SETNE_DX10: o = m(x != y); isFloat = false; break;
                    case FRACT: o = Out(x - std::floor(x)); break;
                    case TRUNC: o = Out(std::trunc(x)); break;
                    case CEIL: o = Out(std::ceil(x)); break;
                    case RNDNE: o = Out(std::nearbyint(x)); break;
                    case FLOOR: o = Out(std::floor(x)); break;
                    case MOV: o = v[0]; break;
                    case AND_INT: o = v[0] & v[1]; isFloat = false; break;
                    case OR_INT: o = v[0] | v[1]; isFloat = false; break;
                    case XOR_INT: o = v[0] ^ v[1]; isFloat = false; break;
                    case NOT_INT: o = ~v[0]; isFloat = false; break;
                    case ADD_INT: o = v[0] + v[1]; isFloat = false; break;
                    case SUB_INT: o = v[0] - v[1]; isFloat = false; break;
                    case MAX_INT: o = u32(ix > iy ? ix : iy); isFloat = false; break;
                    case MIN_INT: o = u32(ix < iy ? ix : iy); isFloat = false; break;
                    case MAX_UINT: o = v[0] > v[1] ? v[0] : v[1]; isFloat = false; break;
                    case MIN_UINT: o = v[0] < v[1] ? v[0] : v[1]; isFloat = false; break;
                    case SETE_INT: o = m(ix == iy); isFloat = false; break;
                    case SETGT_INT: o = m(ix > iy); isFloat = false; break;
                    case SETGE_INT: o = m(ix >= iy); isFloat = false; break;
                    case SETNE_INT: o = m(ix != iy); isFloat = false; break;
                    case SETGT_UINT: o = m(v[0] > v[1]); isFloat = false; break;
                    case SETGE_UINT: o = m(v[0] >= v[1]); isFloat = false; break;
                    case PRED_SETE: pr = x == y; break;
                    case PRED_SETGT: pr = x > y; break;
                    case PRED_SETGE: pr = x >= y; break;
                    case PRED_SETNE: pr = x != y; break;
                    case PRED_SETE_INT: pr = ix == iy; break;
                    case PRED_SETGT_INT: pr = ix > iy; break;
                    case PRED_SETGE_INT: pr = ix >= iy; break;
                    case PRED_SETNE_INT: pr = ix != iy; break;
                    case PRED_SETGT_UINT: pr = v[0] > v[1]; break;
                    case PRED_SETGE_UINT: pr = v[0] >= v[1]; break;
                    case DOT4: dot += mulz(x, y); break;
                    case DOT4_IEEE: dot += x * y; break;
                    case EXP_IEEE: o = Out(std::exp2(x)); break;
                    case LOG_IEEE:
                    case LOG_CLAMPED: o = Out(std::log2(x)); if (a.op == LOG_CLAMPED && F(o) == -INFINITY) o = 0xFF7FFFFF; break;
                    case RECIP_IEEE: o = Out(1.0f / x); break;
                    case RECIPSQRT_IEEE: o = Out(1.0f / std::sqrt(x)); break;
                    case SQRT_IEEE: o = Out(std::sqrt(x)); break;
                    case FLT_TO_INT: o = std::isnan(x) ? 0 : x >= 2147483648.f ? 0x7FFFFFFF : x < -2147483648.f ? 0x80000000 : u32(int32_t(x)); isFloat = false; break;
                    case INT_TO_FLT: o = U(float(ix)); break;
                    case UINT_TO_FLT: o = U(float(v[0])); break;
                    case ASHR_INT: o = u32(ix >> (v[1] & 31)); isFloat = false; break;
                    case LSHR_INT: o = v[0] >> (v[1] & 31); isFloat = false; break;
                    case LSHL_INT: o = v[0] << (v[1] & 31); isFloat = false; break;
                    case MULADD: o = mad == 2 ? MaddConsole(v[0], v[1], v[2], true) : Out(In(Out(mulz(x, y))) + z); break;
                    case MULADD_IEEE: o = mad == 2 ? MaddConsole(v[0], v[1], v[2], false) : Out(mad ? std::fma(x, y, z) : In(Out(x * y)) + z); break;
                    case CNDE: o = x == 0 ? v[1] : v[2]; break;
                    case CNDGT: o = x > 0 ? v[1] : v[2]; break;
                    case CNDGE: o = x >= 0 ? v[1] : v[2]; break;
                    case CNDE_INT: o = ix == 0 ? v[1] : v[2]; break;
                    case CNDGT_INT: o = ix > 0 ? v[1] : v[2]; break;
                    case CNDGE_INT: o = ix >= 0 ? v[1] : v[2]; break;
                    default: return Err("ALU opcode", a.op);
                    }
                    if (pr >= 0) {
                        o = pr ? 0x3F800000 : 0;
                        if (a.execMask) clauseActive = active && pr;  // the mask changes at the end of the clause (vertex/glsl/cf_split.h)
                    }
                    if (a.omod) o = Out(F(o) * (a.omod == 1 ? 2.f : a.omod == 2 ? 4.f : .5f));
                    if (a.clamp && isFloat) { const float f = F(o); o = U(std::isnan(f) || f <= 0 ? 0.f : f > 1 ? 1.f : f); }
                    res[sl] = o;
                }
                for (int sl = 0; sl < 4; sl++)
                    if (has[sl] && (g[sl].op == DOT4 || g[sl].op == DOT4_IEEE)) res[sl] = Out(dot);
                for (int sl = 0; sl < 5; sl++) {
                    pvSeen[sl] = has[sl];
                    if (!has[sl]) continue;
                    (sl < 4 ? pv[sl] : ps) = res[sl];
                    if (g[sl].write && active) gpr[g[sl].dst][g[sl].dchan] = res[sl];
                }

            }
            active = clauseActive;
            if (type == CFA_POP_AFTER && !pop(1)) return Err("stack underflow", pc);
            if (type == CFA_POP2_AFTER && !pop(2)) return Err("stack underflow", pc);
            if (type == CFA_BREAK) return Err("ALU_BREAK", pc);
            pc++;
            continue;
        }
        const u32 op = w1 >> 23 & 0x7F, pops = w1 & 7;
        u32 next = pc + 1;
        switch (op) {
        case CF_NOP: case CF_CALL_FS: break;
        case CF_TEX: case CF_VTX: case CF_VTX_TC: {
            const u32 n = (w1 >> 10 & 7) + (w1 >> 19 & 1) * 8 + 1;
            if (w0 & 1) return Err("fetch clause not on 16 bytes", w0);
            for (u32 i = 0; i < n; i++) {
                const u32 q = w0 + 2 * i;
                if (q + 2 > nq) return Err("fetch out of range", q);
                const u32 a = W(q, 0), b = W(q, 1), c = W(q + 1, 0);
                if ((a & 31) != 0 || (a >> 5 & 3) != 2 || (a >> 23 & 1) || (b >> 22 & 63) != 35 || !(b >> 21 & 1) || (c >> 16 & 3)) return Err("fetch form", a);
                const u32 blk = (a >> 8 & 0xFF) - fetchBase, idx = gpr[a >> 16 & 0x7F][a >> 24 & 3], off = c & 0xFFFF;
                if (off) return Err("fetch offset", off);
                if (blk >= 16 || !block[blk]) return Err("fetch buffer", a >> 8 & 0xFF);
                if (!active) continue;
                const u32 at = idx;
                if (at >= blockVec4[blk]) return Err("fetch out of the uniform block", at);
                u32 v[4];
                std::memcpy(v, block[blk] + at * 4, 16);
                for (int k = 0; k < 4; k++) {
                    const u32 sel = b >> (9 + 3 * k) & 7;
                    if (sel == 7) continue;
                    gpr[b & 0x7F][k] = sel < 4 ? v[sel] : sel == 5 ? 0x3F800000 : 0;
                }
            }
            break;
        }
        case CF_JUMP: if (!active) { if (!pop(pops)) return Err("stack underflow", pc); next = w0; } break;
        case CF_PUSH: stack.push_back(active); break;
        case CF_ELSE:
            if (stack.empty()) return Err("ELSE without IF", pc);
            active = stack.back() && !active && !broken;
            if (!active) { if (!pop(pops)) return Err("stack underflow", pc); next = w0; }
            break;
        case CF_POP: if (!pop(pops)) return Err("stack underflow", pc); next = w0; break;
        case CF_LOOP_START: case CF_LOOP_START_DX10: case CF_LOOP_START_NO_AL:
            if (op == CF_LOOP_START) return Err("LOOP_START with a loop constant", pc);
            if (!active) { next = w0; break; }
            loops.push_back({u32(stack.size()), broken});
            broken = false;
            break;
        case CF_LOOP_BREAK: if (active) { broken = true; active = false; } break;
        case CF_LOOP_CONTINUE: return Err("LOOP_CONTINUE", pc);
        case CF_LOOP_END:
            if (loops.empty() || stack.size() != loops.back().depth) return Err("unbalanced stack at LOOP_END", pc);
            if (broken || (cfRule == 3 && active)) { broken = loops.back().active; active = cfRule != 2 || loops.size() == 1; loops.pop_back(); }
            else next = w0;
            break;
        case CF_EXPORT: case CF_EXPORT_DONE: {
            const u32 type = w0 >> 13 & 3, base = w0 & 0x1FFF, r = w0 >> 15 & 0x7F, burst = (w1 >> 17 & 15) + 1;
            for (u32 i = 0; i < burst; i++) {
                u32 v[4];
                for (int k = 0; k < 4; k++) {
                    const u32 sel = w1 >> (3 * k) & 7;
                    v[k] = sel < 4 ? gpr[r + i][sel] : sel == 5 ? 0x3F800000 : 0;
                }
                if (type == EXP_POS && base + i == 60) { std::memcpy(pos, v, 16); posDone = true; }
                else if (type == EXP_PARAM && base + i < 32) { std::memcpy(param[base + i], v, 16); paramMask |= 1u << (base + i); }
                else return Err("export target", w0);
            }
            break;
        }
        default: return Err("CF opcode", op);
        }
        if (w1 >> 21 & 1) {
            if (!stack.empty() || !loops.empty()) return Err("stack not empty at the end", u32(stack.size()));
            return true;
        }
        pc = next;
    }
}

}  // namespace r700
