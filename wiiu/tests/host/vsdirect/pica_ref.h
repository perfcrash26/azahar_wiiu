// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// PICA vertex shader reference in Azahar's interpreter rules or in today's GLSL rules (T2).
// From gxlab core / guests/3ds/i9 at d1f0b22 (branch citra-i9), where these tests were written; test-only code.

// PICA vertex program reference for the i9 tests. Control flow follows Azahar's RunInterpreter; arithmetic in two
// flavours: azahar = the interpreter's own rules (checked bit for bit against it), else today's GLSL rules
// (gx2_vs_gsel + gx2_vs_nofma), which the direct compiler and CafeGLSL's programs must match:
//   MUL: 0 * inf = NaN (interpreter 0); RCP / RSQ: not written where x = 0 / x <= 0 or NaN (interpreter: inf / NaN);
//   MAX / MIN: the other operand when one is NaN (interpreter: src2); dot products start at x, not 0 + x (sign of 0);
//   LG2(0): -FLT_MAX (LOG_CLAMPED, what CafeGLSL uses), interpreter -inf.
#pragma once
#include <cmath>
#include <cstring>
#include <vector>

#include "video_core/renderer_gx2/vertex/gx2_direct/r700/picavs.h"

namespace i9 {

struct PicaRef {
    const VsInput *in;
    bool azahar = false, flush = false;
    float input[16][4] = {}, temp[16][4], out[16][4];
    const float (*f)[4] = nullptr;  // 96
    u32 b = 0;                      // bool uniforms
    u8 i[4][4] = {};                // x y z w
    bool cc[2] = {};
    int32_t a[3] = {};
    const char *err = nullptr;
    u32 steps = 0;
    bool quirk = false;             // an interpreter-only control-flow rule mattered (stack overflow, 4 pops at once)
    bool nanCmp = false;            // a CMP / SGE / SLT saw a NaN
    mutable bool infZero = false;   // a product inf * 0

    static u32 U(float v) { u32 r; std::memcpy(&r, &v, 4); return r; }
    static float F(u32 v) { float r; std::memcpy(&r, &v, 4); return r; }
    float Z(float v) const { return flush && !(U(v) & 0x7F800000) ? F(U(v) & 0x80000000) : v; }
    float Mul(float x, float y) const {
        x = Z(x); y = Z(y);
        const float r = x * y;
        infZero |= std::isnan(r) && !std::isnan(x) && !std::isnan(y);
        if (azahar && std::isnan(r) && !std::isnan(x) && !std::isnan(y)) return 0.f;
        return Z(r);
    }
    float Add(float x, float y) const { return Z(Z(x) + Z(y)); }
    float Max(float x, float y) const {
        x = Z(x); y = Z(y);
        if (azahar) return x > y ? x : y;
        return std::isnan(x) ? y : std::isnan(y) ? x : x >= y ? x : y;
    }
    float Min(float x, float y) const {
        x = Z(x); y = Z(y);
        if (azahar) return x < y ? x : y;
        return std::isnan(x) ? y : std::isnan(y) ? x : x < y ? x : y;
    }

    bool Run() {
        for (auto &t : temp) t[0] = t[1] = t[2] = 0, t[3] = azahar ? 0.f : 1.f;
        for (auto &t : out) t[0] = t[1] = t[2] = 0, t[3] = azahar ? 0.f : 1.f;
        struct If { u32 elseAt, end, depth; };
        bool jumped;
        struct Call { u32 end, ret; };
        struct Loop { u32 entry, end; u8 left, inc, prev; };
        std::vector<If> ifs;
        std::vector<Call> calls;
        std::vector<Loop> loops;
        u32 pc = in->mainOffset;
        while (true) {
            if (++steps > 100000) { err = "endless"; return false; }
            if (pc >= in->codeWords) { err = "past the program"; return false; }
            const u32 old = pc, w = in->code[pc], op = w >> 26, dest = w >> 10 & 0xFFF, num = w & 0xFF;
            const auto cond = [&]() {
                const bool x = (w >> 25 & 1) == cc[0], y = (w >> 24 & 1) == cc[1];
                switch (w >> 22 & 3) { case 0: return x || y; case 1: return x && y; case 2: return x; default: return y; }
            };
            const bool ub = b >> (w >> 22 & 15) & 1;
            const auto call = [&]() { if (calls.size() == 4) quirk = true; calls.push_back({dest + num, pc + 1}); pc = dest - 1; };
            const auto iff = [&](bool c) { if (c) { if (ifs.size() == 8) quirk = true; ifs.push_back({dest, dest + num, u32(calls.size())}); } else pc = dest - 1; };
            bool stop = false;
            jumped = false;
            if (op >= 0x30) Mad(w);
            else if (op < 0x20 || op == 0x2E || op == 0x2F) { if (!Arith(w)) return false; }
            else switch (op) {
            case 0x21: break;
            case 0x22: stop = true; break;
            case 0x24: call(); break;
            case 0x25: if (cond()) call(); break;
            case 0x26: if (ub) call(); break;
            case 0x27: iff(ub); break;
            case 0x28: iff(cond()); break;
            case 0x29: {
                const u8 *l = i[w >> 22 & 3];
                loops.push_back({pc + 1, dest + 1, l[0], l[2], u8(a[2])});
                a[2] = l[1];
                break;
            }
            case 0x2C: if (cond()) { pc = dest - 1; jumped = true; } break;
            case 0x2D: if (ub == !(num & 1)) { pc = dest - 1; jumped = true; } break;
            default: err = "opcode"; return false;
            }
            if (stop) return true;
            ++pc;
            if (jumped && !azahar) {
                // GLSL is structured: a jump out of an IF side leaves the IF, one to the end of a CALL returns (the interpreter
                // keeps the IF on its stack and runs on past the CALL's end)
                while (!ifs.empty() && ifs.back().depth == calls.size() && pc >= ifs.back().elseAt) ifs.pop_back();
                for (; !calls.empty() && calls.back().end == pc; quirk = true) { pc = calls.back().ret; calls.pop_back(); }
                continue;
            }
            u32 next = old + 1;
            for (int k = 0; k < 4; k++) {
                if (calls.empty() || calls.back().end != next) break;
                if (k < 3) pc = next = calls.back().ret;
                else quirk = true;
                calls.pop_back();
            }
            if (!ifs.empty() && ifs.back().elseAt == old + 1) { pc = ifs.back().end; ifs.pop_back(); }
            if (!loops.empty() && loops.back().end == old + 1) {
                Loop &l = loops.back();
                a[2] += l.inc;
                if (l.left--) pc = l.entry;
                else {
                    pc = l.end;
                    if (loops.size() > 1) a[2] = l.prev;
                    loops.pop_back();
                }
            }
        }
    }

    // the generator's EmitVtx: position (as exported) and the varyings
    struct Vtx { float pos[4], color[4], tc0[2], tc1[2], tc2[2], tc0w, quat[4], view[3]; };
    Vtx Emit(bool flip) const {
        float attr[16][4];
        for (auto &t : attr) t[0] = t[1] = t[2] = 0, t[3] = 1;
        for (int r = 0; r < 16; r++)
            if (in->outputMap[r] < in->numOutputs) std::memcpy(attr[in->outputMap[r]], out[r], 16);
        const auto sem = [&](int s) { return in->semAttr[s] < in->numOutputs ? attr[in->semAttr[s]][in->semComp[s]] : 1.0f; };
        Vtx v;
        for (int k = 0; k < 4; k++) v.pos[k] = sem(k);
        const float ndc = Mul(v.pos[2], Z(1.0f / Z(v.pos[3])));
        float z = v.pos[2];
        if (ndc > 0.f && ndc < 0.000001f) z = 0.f;
        if (ndc < -1.f && ndc > -1.00001f) z = -v.pos[3];
        v.pos[2] = -z;
        if (flip) v.pos[1] = -v.pos[1];
        for (int k = 0; k < 4; k++) v.quat[k] = sem(4 + k);
        for (int k = 0; k < 4; k++) v.color[k] = Min(std::fabs(sem(8 + k)), 1.0f);
        v.tc0[0] = sem(12); v.tc0[1] = sem(13); v.tc1[0] = sem(14); v.tc1[1] = sem(15);
        v.tc0w = sem(16);
        for (int k = 0; k < 3; k++) v.view[k] = sem(18 + k);
        v.tc2[0] = sem(22); v.tc2[1] = sem(23);
        return v;
    }

private:
    const float *Reg(u32 r, u32 areg) {
        static const float ones[4] = {1, 1, 1, 1};
        if (r < 16) return input[r];
        if (r < 32) return temp[r - 16];
        u32 k = r - 32;
        if (areg) {
            int32_t o = a[areg - 1];
            if (o < -128 || o > 127) o = 0;
            k = u32(int32_t(k) + o) & 0x7F;
            if (k >= 96) return ones;
        }
        return f[k];
    }
    static void Swz(const float *r, u32 desc, int which, float v[4]) {
        const u32 sh = which == 0 ? 5 : which == 1 ? 14 : 23, neg = desc >> (which == 0 ? 4 : which == 1 ? 13 : 22) & 1;
        for (int k = 0; k < 4; k++) { const float x = r[desc >> (sh + 2 * (3 - k)) & 3]; v[k] = neg ? F(U(x) ^ 0x80000000) : x; }
    }
    float *Dst(u32 d) { static float dummy[4]; return d < 16 ? out[d] : d < 32 ? temp[d - 16] : dummy; }
    static bool On(u32 desc, int k) { return desc & (8 >> k); }
    void Mad(u32 w) {
        const u32 desc = in->swizzle[w & 31], ar = w >> 22 & 3;
        const bool inv = (w >> 26) < 0x38;
        float x[4], y[4], z[4];
        Swz(Reg(w >> 17 & 31, 0), desc, 0, x);
        Swz(inv ? Reg(w >> 12 & 31, 0) : Reg(w >> 10 & 127, ar), desc, 1, y);
        Swz(inv ? Reg(w >> 5 & 127, ar) : Reg(w >> 5 & 31, 0), desc, 2, z);
        float *d = Dst(w >> 24 & 31);
        for (int k = 0; k < 4; k++) if (On(desc, k)) d[k] = Add(Mul(x[k], y[k]), z[k]);
    }
    bool Arith(u32 w) {
        const u32 op = w >> 26, desc = in->swizzle[w & 127], ar = w >> 19 & 3;
        const bool inv = op == 0x18 || op == 0x19 || op == 0x1A || op == 0x1B;
        float x[4], y[4], r[4];
        Swz(inv ? Reg(w >> 14 & 31, 0) : Reg(w >> 12 & 127, ar), desc, 0, x);
        Swz(inv ? Reg(w >> 7 & 127, ar) : Reg(w >> 7 & 31, 0), desc, 1, y);
        const auto all = [&](float v) { r[0] = r[1] = r[2] = r[3] = v; };
        switch (op) {
        case 0x00: for (int k = 0; k < 4; k++) r[k] = Add(x[k], y[k]); break;
        case 0x01: case 0x02: case 0x03: case 0x18: {
            const int n = op == 0x01 ? 3 : 4;
            if (op == 0x03 || op == 0x18) x[3] = 1.f;
            float s = azahar ? Add(0.f, Mul(x[0], y[0])) : Mul(x[0], y[0]);
            for (int k = 1; k < n; k++) s = Add(s, Mul(x[k], y[k]));
            all(s);
            break;
        }
        case 0x05: all(Z(std::exp2(Z(x[0])))); break;
        case 0x06: { const float l = std::log2(Z(x[0])); all(!azahar && l == -INFINITY ? F(0xFF7FFFFF) : l); break; }
        case 0x08: for (int k = 0; k < 4; k++) r[k] = Mul(x[k], y[k]); break;
        case 0x09: case 0x1A: for (int k = 0; k < 4; k++) nanCmp |= On(desc, k) && (std::isnan(x[k]) || std::isnan(y[k]));
            for (int k = 0; k < 4; k++) r[k] = Z(x[k]) >= Z(y[k]) ? 1.f : 0.f; break;
        case 0x0A: case 0x1B: for (int k = 0; k < 4; k++) r[k] = Z(x[k]) < Z(y[k]) ? 1.f : 0.f; break;
        case 0x0B: for (int k = 0; k < 4; k++) r[k] = Z(std::floor(Z(x[k]))); break;
        case 0x0C: for (int k = 0; k < 4; k++) r[k] = Max(x[k], y[k]); break;
        case 0x0D: for (int k = 0; k < 4; k++) r[k] = Min(x[k], y[k]); break;
        case 0x0E: if (!azahar && Z(x[0]) == 0) return true; all(Z(1.0f / Z(x[0]))); break;
        case 0x0F: if (!azahar && !(Z(x[0]) > 0)) return true; all(Z(1.0f / std::sqrt(Z(x[0])))); break;
        case 0x12: for (int k = 0; k < 2; k++) if (On(desc, k)) a[k] = x[k] >= -2147483648.f && x[k] < 2147483648.f ? int32_t(x[k]) : INT32_MIN; return true;
        case 0x13: std::memcpy(r, x, 16); break;
        case 0x2E: case 0x2F:
            for (int k = 0; k < 2; k++) {
                const float p = Z(x[k]), q = Z(y[k]);
                nanCmp |= std::isnan(p) || std::isnan(q);
                switch (k ? w >> 21 & 7 : w >> 24 & 7) {
                case 0: cc[k] = p == q; break; case 1: cc[k] = p != q; break; case 2: cc[k] = p < q; break;
                case 3: cc[k] = p <= q; break; case 4: cc[k] = p > q; break; case 5: cc[k] = p >= q; break;
                default: err = "compare mode"; return false;
                }
            }
            return true;
        default: err = "opcode"; return false;
        }
        float *d = Dst(w >> 21 & 31);
        for (int k = 0; k < 4; k++) if (On(desc, k)) d[k] = r[k];
        return true;
    }
};

}  // namespace i9
