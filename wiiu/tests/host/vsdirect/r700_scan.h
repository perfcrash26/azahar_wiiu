// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// R700 microcode rule checks (r700scan's checks in C++): T3 of the direct vertex compiler tests.
// From gxlab core / guests/3ds/i9 at d1f0b22 (branch citra-i9), where these tests were written; test-only code.

// Rule checks over a finished R700 vertex program (tools/r700scan.py's checks on the words themselves, host tests):
// read ports, trans constants, constant windows, literals, PV / PS of empty slots, double writes, predicate placement,
// barriers, clause sizes, GPR range, stack depth, fetch clause form. Returns the number of violations.
#pragma once
#include <cstdio>
#include <functional>

#include "video_core/renderer_gx2/vertex/gx2_direct/r700/isa.h"

namespace r700 {

struct ScanStats { u32 insts = 0, groups = 0, aluClauses = 0, fetchClauses = 0, fetches = 0, cf = 0, maxGpr = 0, stack = 0, literals = 0, maxSlots = 0, execPreds = 0, push[3] = {}; };  // push[l] = deepest IF nesting (+ 1) seen inside l loops

inline int Scan(const u8 *code, u32 size, u32 numGprs, u32 numStack, ScanStats &st, const std::function<void(const char *)> &report) {
    const u32 nq = size / 8;
    const auto W = [&](u32 q, u32 k) { return Get(code + 8 * q + 4 * k); };
    int bad = 0;
    char msg[160];
    const auto viol = [&](u32 cf, const char *what, u32 a = 0, u32 b = 0) {
        bad++;
        std::snprintf(msg, sizeof msg, "cf %u: %s (%u, %u)", cf, what, a, b);
        report(msg);
    };
    const auto useGpr = [&](u32 cf, u32 r) {
        if (r >= 123) return;  // clause temporaries 124-127; 123 = CafeGLSL's target for OP3 results only read as PV
        if (r > st.maxGpr) st.maxGpr = r;
        if (r >= numGprs) viol(cf, "GPR past NUM_GPRS", r, numGprs);
    };
    u32 depth = 0, loops = 0, started = 0, maxStack = 1;
    bool maskOpen = false;  // the CF word before was a pushed predicate: JUMP must follow, else code meant for both sides runs masked
    const auto track = [&]() { if (loops < 3 && depth + 1 > st.push[loops]) st.push[loops] = depth + 1; const u32 s = (started * 8 + depth + (depth ? 2 : 0) + 3) / 4; if (s > maxStack) maxStack = s; };
    for (u32 pc = 0; pc < nq; pc++) {
        const u32 w0 = W(pc, 0), w1 = W(pc, 1);
        st.cf++;
        if (maskOpen && (w1 >> 26 & 15) >= 8) viol(pc, "ALU clause between the predicate and its JUMP");
        maskOpen = (w1 >> 26 & 15) == CFA_PUSH_BEFORE;
        if ((w1 >> 26 & 15) >= 8) {
            const u32 type = w1 >> 26 & 15, kmode[2] = {w0 >> 30, w1 & 3};
            u32 s = w0 & 0x3FFFFF;
            const u32 slots = (w1 >> 18 & 0x7F) + 1, end = s + slots;
            if (!(w1 >> 31)) viol(pc, "no barrier");
            if (end > nq) { viol(pc, "clause past the program"); return bad; }
            if (slots > st.maxSlots) st.maxSlots = slots;
            st.aluClauses++;
            if (type == CFA_PUSH_BEFORE) { depth++; track(); }
            bool prev[5] = {}, predSeen = false;
            while (s < end) {
                Alu g[5];
                bool has[5] = {};
                int lit = -1, pred = 0;
                bool ended = false;
                for (int n = 0; n < 5 && s < end && !ended; n++) {
                    Alu a;
                    Decode(W(s, 0), W(s, 1), a);
                    s++;
                    int slot = a.dchan;
                    if (TransOnly(a.op) || has[slot]) slot = 4;
                    if (has[slot]) viol(pc, "slot used twice", s);
                    has[slot] = true;
                    g[slot] = a;
                    st.insts++;
                    for (int k = 0; k < NumSrc(a.op); k++) if (a.src[k].sel == SEL_LIT && a.src[k].chan > lit) lit = a.src[k].chan;
                    if (!IsOp3(a.op) && a.execMask) { pred++; st.execPreds++; }
                    ended = a.last;
                }
                if (!ended) viol(pc, "group without LAST", s);
                if (lit >= 0) { s += lit >= 2 ? 2 : 1; st.literals += u32(lit) + 1; }
                if (s > end) viol(pc, "literals past the clause", s);
                st.groups++;
                if (predSeen) viol(pc, "ALU group after an exec-mask predicate");
                if (pred) predSeen = true;
                if (pred && type != CFA_PUSH_BEFORE && type != CFA_BREAK) viol(pc, "predicate without a push", type);
                u8 port[3][4];
                for (auto &p : port) for (u8 &q : p) q = 0xFF;
                u32 cf[2] = {}, ncf = 0;
                const auto gprPort = [&](u32 cyc, u32 ch, u32 sel) {
                    if (port[cyc][ch] == 0xFF) port[cyc][ch] = u8(sel);
                    else if (port[cyc][ch] != sel) viol(pc, "GPR read port", sel, ch);
                };
                const auto constPort = [&](u32 sel, u32 ch) {
                    const u32 k = sel << 1 | ch >> 1;
                    for (u32 i = 0; i < ncf; i++) if (cf[i] == k) return;
                    if (ncf == 2) viol(pc, "constant read port", sel, ch);
                    else cf[ncf++] = k;
                };
                for (int sl = 0; sl < 5; sl++) {
                    if (!has[sl]) continue;
                    const Alu &a = g[sl];
                    const int n = NumSrc(a.op);
                    if (a.bank > (sl < 4 ? 5 : 3)) { viol(pc, "bank swizzle", a.bank); continue; }
                    int cc = 0;
                    if (sl == 4) for (int k = 0; k < n; k++) cc += IsConst(a.src[k].sel);
                    if (cc > 2) viol(pc, "trans constants", u32(cc));
                    for (int k = 0; k < n; k++) {
                        const Src &r = a.src[k];
                        const u32 cyc = sl < 4 ? kVecCycle[a.bank][k] : kSclCycle[a.bank][k];
                        if (r.sel < 128) {
                            useGpr(pc, r.sel);
                            if (sl == 4 && cyc < u32(cc)) viol(pc, "trans GPR cycle", cyc, u32(cc));
                            if (!(sl < 4 && k == 1 && r.sel == a.src[0].sel && r.chan == a.src[0].chan)) gprPort(cyc, r.chan, r.sel);
                        } else if (IsKc(r.sel)) {
                            const int b = r.sel >= 160;
                            if (u32(r.sel - (b ? 160 : 128)) >= 16 * (kmode[b] >= 2 ? 2 : kmode[b])) viol(pc, "constant outside the window", r.sel);
                            constPort(r.sel, r.chan);
                        } else if (r.sel == SEL_PV || r.sel == SEL_PS) {
                            if (!prev[r.sel == SEL_PV ? r.chan : 4]) viol(pc, "PV / PS of an empty slot", r.sel, r.chan);
                            if (sl == 4 && cc && cyc < u32(cc)) viol(pc, "trans PV / PS cycle", cyc, u32(cc));
                        }
                    }
                    if (a.write) {
                        useGpr(pc, a.dst);
                        for (int k = 0; k < sl; k++)
                            if (has[k] && g[k].write && g[k].dst == a.dst && g[k].dchan == a.dchan && a.dst != 123) viol(pc, "double write", a.dst, a.dchan);
                    }
                }
                for (int k = 0; k < 5; k++) prev[k] = has[k];
            }
            if (type == CFA_POP_AFTER) depth--;
            if (type == CFA_POP2_AFTER) depth -= 2;
            continue;
        }
        const u32 op = w1 >> 23 & 0x7F;
        if (!(w1 >> 31) && op != CF_CALL_FS) viol(pc, "no barrier");
        if (op == CF_VTX || op == CF_VTX_TC || op == CF_TEX) {
            const u32 n = (w1 >> 10 & 7) + (w1 >> 19 & 1) * 8 + 1;
            st.fetchClauses++;
            st.fetches += n;
            if (w0 & 1) viol(pc, "fetch clause alignment", w0);
            u32 written[4] = {};
            for (u32 i = 0; i < n && w0 + 2 * i + 2 <= nq; i++) {
                const u32 a = W(w0 + 2 * i, 0), b = W(w0 + 2 * i, 1), sg = a >> 16 & 0x7F;
                useGpr(pc, sg); useGpr(pc, b & 0x7F);
                if (written[sg >> 5] >> (sg & 31) & 1) viol(pc, "fetch reads a register fetched in the same clause", sg);
                written[b >> 5 & 3] |= 1u << (b & 31);
            }
        } else if (op == CF_LOOP_START_DX10) { loops++; started++; track(); }
        else if (op == CF_LOOP_END) loops--;
        else if (op == CF_POP) depth -= w1 & 7;
        else if (op == CF_EXPORT || op == CF_EXPORT_DONE) useGpr(pc, (w0 >> 15 & 0x7F) + (w1 >> 17 & 15));
        if ((op == CF_JUMP || op == CF_ELSE || op == CF_POP || op == CF_LOOP_START_DX10 || op == CF_LOOP_END || op == CF_LOOP_BREAK) && w0 >= nq) viol(pc, "jump target", w0);
        if (w1 >> 21 & 1) break;
    }
    if (depth || loops) viol(0, "unbalanced control flow", depth, loops);
    st.stack = maxStack;
    if (maxStack > numStack) viol(0, "STACK_SIZE too small", numStack, maxStack);
    return bad;
}

}  // namespace r700
