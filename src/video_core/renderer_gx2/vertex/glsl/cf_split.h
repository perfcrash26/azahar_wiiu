// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <cstdint>
#include <vector>

namespace GX2 {

/// I1b (gx2_vs_cfsplit): rewrites a compiled R7xx vertex program so that no exec-mask predicate
/// (OP2 PRED_SET* with UPDATE_EXECUTE_MASK) is followed by more ALU groups in its clause, the
/// pattern that draws nothing on the console (vertex/glsl/pred_scan.h; gxlab kdd / krg2). CafeGLSL
/// schedules ALU work after the IF predicate; clearing the mask bit alone does not help (kdd
/// pmafter), so the predicate moves into a clause of its own, the form Mesa's r600 emits:
///
///   ALU_PUSH_BEFORE { ...; PRED_SETxx __, a, b (M); trailing groups }       (one CF)
/// becomes
///   ALU             { ...; SETxx_DX10 / SETxx_INT Rt, a, b; trailing groups } (same body)
///   ALU_PUSH_BEFORE { PRED_SETNE_INT __, Rt, 0 (M) }                         (new CF + body)
///
/// The compare keeps its slot, operands, bank swizzle and kcache, so read ports, PV and kcache
/// locks are unchanged; Rt = one new GPR (NUM_GPRS + 1). The trailing groups still run under the
/// old exec mask (the mask changes at the end of the predicate's clause, as before), the push
/// happens one clause later with the same mask, and CF addresses (jumps, loops, else, pop, call)
/// and clause addresses are relocated. Programs it can't prove safe are left unchanged (bail:
/// the run-time guard / CPU VS still covers them). Words are read and written as little-endian
/// bytes: any host (unit test: wiiu/tests/host/gx2/cfsplit_test.cpp).
namespace CfSplitBail {
enum : int {
    None = 0,
    BadProgram,  // CF walk out of range / no end of program / clause bodies inside the CF list
    ManyPreds,   // more than one exec-mask predicate in a clause with a site
    Opcode,      // a predicate without a plain SETxx twin (PUSH / INV / POP forms, UINT)
    WriteMask,   // the predicate also writes a GPR
    PredSel,     // a trailing or the predicate instruction is itself predicated (PRED_SEL)
    PvRead,      // the group after the predicate reads its PV / PS
    Gprs,        // no free GPR for the compare result
};
}

inline const char* CfSplitBailName(int b) {
    static const char* const names[] = {"none",     "badprogram", "manypreds", "opcode",
                                        "writemask", "predsel",   "pvread",    "gprs"};
    return b >= 0 && b <= CfSplitBail::Gprs ? names[b] : "?";
}

struct CfSplitResult {
    int splits = 0; // clauses split (0: out untouched)
    int bail = 0;   // CfSplitBail; out untouched
};

namespace cfsplit_detail {
inline std::uint32_t Rd(const std::uint8_t* b, std::uint32_t i) {
    const std::uint8_t* p = b + 4 * i;
    return std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 | std::uint32_t(p[2]) << 16 |
           std::uint32_t(p[3]) << 24;
}
inline void Wr(std::uint8_t* b, std::uint32_t i, std::uint32_t v) {
    std::uint8_t* p = b + 4 * i;
    p[0] = std::uint8_t(v), p[1] = std::uint8_t(v >> 8), p[2] = std::uint8_t(v >> 16),
    p[3] = std::uint8_t(v >> 24);
}
// PRED_SETxx -> the SETxx with an integer (0 / ~0) result and the same compare; 0 = none
inline std::uint32_t SetTwin(std::uint32_t op) {
    switch (op) {
    case 0x20: return 0x0C; // PRED_SETE      -> SETE_DX10
    case 0x21: return 0x0D; // PRED_SETGT     -> SETGT_DX10
    case 0x22: return 0x0E; // PRED_SETGE     -> SETGE_DX10
    case 0x23: return 0x0F; // PRED_SETNE     -> SETNE_DX10
    case 0x42: return 0x3A; // PRED_SETE_INT  -> SETE_INT
    case 0x43: return 0x3B; // PRED_SETGT_INT -> SETGT_INT
    case 0x44: return 0x3C; // PRED_SETGE_INT -> SETGE_INT
    case 0x45: return 0x3D; // PRED_SETNE_INT -> SETNE_INT
    default: return 0;
    }
}
constexpr std::uint32_t OpPredSetneInt = 0x45;
constexpr std::uint32_t SelZero = 248, SelPv = 254, SelPs = 255;
struct Site {
    std::uint32_t cf;   // CF index of the clause
    std::uint32_t inst; // qword index of the predicate
    std::uint32_t chan; // its DST_CHAN (keeps its slot)
    std::uint32_t mp;   // its UPDATE_EXECUTE_MASK / UPDATE_PRED bits
};
// true if the ALU instruction reads sel (any source; OP3 also src2) with chan (or any chan if < 0)
inline bool Reads(std::uint32_t a0, std::uint32_t a1, std::uint32_t sel, int chan) {
    const auto hit = [&](std::uint32_t s, std::uint32_t c) {
        return s == sel && (chan < 0 || c == std::uint32_t(chan));
    };
    if (hit(a0 & 0x1FF, (a0 >> 10) & 3) || hit((a0 >> 13) & 0x1FF, (a0 >> 23) & 3))
        return true;
    return ((a1 >> 15) & 7) && hit(a1 & 0x1FF, (a1 >> 10) & 3);
}
// One ALU clause (CF q: w0, w1): its predicate site, if any, into sites; body_start lowered to its
// body. A CfSplitBail (None: go on)
inline int ScanAluClause(const std::uint8_t* b, std::uint32_t q, std::uint32_t w0, std::uint32_t w1,
                         std::uint32_t nq, std::uint32_t& body_start, std::vector<Site>& sites) {
    const std::uint32_t addr = w0 & 0x3FFFFF, end = addr + ((w1 >> 18) & 0x7F) + 1;
    if (end > nq) {
        return CfSplitBail::BadProgram;
    }
    body_start = addr < body_start ? addr : body_start;
    // groups: [start, last instruction], then literals
    std::uint32_t starts[129], lasts[129], groups = 0;
    int preds = 0, pred_group = -1; // pred_group: the first predicate's
    std::uint32_t pred_inst = 0;
    for (std::uint32_t s = addr; s < end && groups < 128;) {
        starts[groups] = s;
        int lit = -1;
        while (s < end) {
            const std::uint32_t a0 = Rd(b, 2 * s), a1 = Rd(b, 2 * s + 1);
            if ((a0 & 0x1FF) == 253 && static_cast<int>((a0 >> 10) & 3) > lit)
                lit = (a0 >> 10) & 3;
            if (((a0 >> 13) & 0x1FF) == 253 && static_cast<int>((a0 >> 23) & 3) > lit)
                lit = (a0 >> 23) & 3;
            if ((a1 >> 15) & 7) { // OP3: src2
                if ((a1 & 0x1FF) == 253 && static_cast<int>((a1 >> 10) & 3) > lit)
                    lit = (a1 >> 10) & 3;
            } else if ((a1 >> 2) & 1) {
                if (preds++ == 0)
                    pred_group = static_cast<int>(groups), pred_inst = s;
            }
            s++;
            if (a0 >> 31)
                break;
        }
        lasts[groups++] = s - 1;
        if (lit >= 0)
            s += lit >= 2 ? 2 : 1;
    }
    if (preds == 0 || pred_group + 1 >= static_cast<int>(groups))
        return CfSplitBail::None; // no predicate, or it is in the last group: the console-safe form
    if (preds > 1) {
        return CfSplitBail::ManyPreds;
    }
    const std::uint32_t p0 = Rd(b, 2 * pred_inst), p1 = Rd(b, 2 * pred_inst + 1);
    if (!SetTwin((p1 >> 7) & 0x7FF)) {
        return CfSplitBail::Opcode;
    }
    if ((p1 >> 4) & 1) {
        return CfSplitBail::WriteMask;
    }
    if ((p0 >> 29) & 3) {
        return CfSplitBail::PredSel;
    }
    const std::uint32_t chan = (p1 >> 29) & 3;
    for (std::uint32_t g = pred_group + 1; g < groups; g++) {
        for (std::uint32_t i = starts[g]; i <= lasts[g]; i++) {
            const std::uint32_t a0 = Rd(b, 2 * i), a1 = Rd(b, 2 * i + 1);
            if ((a0 >> 29) & 3) {
                return CfSplitBail::PredSel;
            }
            // the next group may read the predicate's result as PV (its slot) or PS
            if (g == static_cast<std::uint32_t>(pred_group) + 1 &&
                (Reads(a0, a1, SelPv, static_cast<int>(chan)) || Reads(a0, a1, SelPs, -1))) {
                return CfSplitBail::PvRead;
            }
        }
    }
    sites.push_back({q, pred_inst, chan, p1 & 0xC});
    return CfSplitBail::None;
}
} // namespace cfsplit_detail

/// num_gprs = SQ_PGM_RESOURCES_VS.NUM_GPRS; on splits > 0, out = the new program (size =
/// out.size()) and out_gprs its NUM_GPRS
inline CfSplitResult CfSplit(const void* program, std::uint32_t size, std::uint32_t num_gprs,
                             std::vector<std::uint8_t>& out, std::uint32_t& out_gprs) {
    using namespace cfsplit_detail;
    const auto* b = static_cast<const std::uint8_t*>(program);
    CfSplitResult res;
    const std::uint32_t nq = size / 8;
    std::vector<Site> sites;
    std::uint32_t ncf = 0, body_start = nq;
    bool eop = false;
    for (std::uint32_t q = 0; q < nq && !eop; q++) {
        const std::uint32_t w0 = Rd(b, 2 * q), w1 = Rd(b, 2 * q + 1);
        ncf = q + 1;
        if (((w1 >> 26) & 0xF) < 8) { // not ALU
            const std::uint32_t cf = (w1 >> 23) & 0x7F;
            if (cf >= 1 && cf <= 3 && w0 < body_start) // TEX / VTX / VTX_TC bodies
                body_start = w0;
            eop = (w1 >> 21) & 1;
            continue;
        }
        if (const int bail = ScanAluClause(b, q, w0, w1, nq, body_start, sites)) {
            res.bail = bail;
            return res;
        }
    }
    if (!eop || body_start < ncf) {
        res.bail = CfSplitBail::BadProgram;
        return res;
    }
    if (sites.empty())
        return res;
    if (num_gprs >= 120) { // 124-127 = clause temporaries
        res.bail = CfSplitBail::Gprs;
        return res;
    }
    const std::uint32_t ns = static_cast<std::uint32_t>(sites.size()), temp = num_gprs;
    const std::uint32_t new_ncf = ncf + ns;
    // bodies move by an even number of qwords (fetch clauses are 16-byte aligned)
    const std::uint32_t delta = new_ncf > body_start ? (new_ncf - body_start + 1) & ~1u : 0;
    const std::uint32_t tail = (nq + delta + 1) & ~1u; // the new single-group bodies, 2 qwords each
    const std::uint32_t new_nq = (tail + 2 * ns + 31) & ~31u;
    out.assign(new_nq * 8, 0);
    std::uint8_t* o = out.data();
    for (std::uint32_t q = body_start; q < nq; q++)
        Wr(o, 2 * (q + delta), Rd(b, 2 * q)), Wr(o, 2 * (q + delta) + 1, Rd(b, 2 * q + 1));
    const auto remap = [&](std::uint32_t t) {
        std::uint32_t n = t;
        for (const auto& s : sites)
            n += s.cf < t;
        return n;
    };
    std::uint32_t j = 0, k = 0;
    for (std::uint32_t q = 0; q < ncf; q++, j++) {
        std::uint32_t w0 = Rd(b, 2 * q), w1 = Rd(b, 2 * q + 1);
        if (((w1 >> 26) & 0xF) >= 8) {
            w0 = (w0 & ~0x3FFFFFu) | ((w0 & 0x3FFFFF) + delta);
            if (k < ns && sites[k].cf == q) {
                const Site& s = sites[k];
                const std::uint32_t type = (w1 >> 26) & 0xF;
                Wr(o, 2 * j, w0), Wr(o, 2 * j + 1, (w1 & ~(0xFu << 26)) | (8u << 26)); // plain ALU
                // the predicate's twin in the same slot, writing Rt.chan
                const std::uint32_t pi = s.inst + delta, p1 = Rd(o, 2 * pi + 1);
                const std::uint32_t t1 = (p1 & 0x001C0003) | (SetTwin((p1 >> 7) & 0x7FF) << 7) |
                                         (1u << 4) | (temp << 21) | (s.chan << 29);
                Wr(o, 2 * pi + 1, t1);
                // the new clause: PRED_SETNE_INT __.chan, Rt.chan, 0, same exec / pred updates
                const std::uint32_t at = tail + 2 * k;
                Wr(o, 2 * at, temp | (s.chan << 10) | (SelZero << 13) | (1u << 31));
                Wr(o, 2 * at + 1, s.mp | (OpPredSetneInt << 7) | (s.chan << 29));
                j++;
                Wr(o, 2 * j, at);
                Wr(o, 2 * j + 1, (1u << 31) | (w1 & (1u << 30)) | (type << 26) | (w1 & (1u << 25)));
                k++;
                continue;
            }
        } else {
            const std::uint32_t cf = (w1 >> 23) & 0x7F;
            if (cf >= 1 && cf <= 3)
                w0 += delta; // fetch clause body
            else if (cf >= 4 && cf <= 18)
                w0 = remap(w0); // loops, jumps, else, push / pop, call: CF indices
        }
        Wr(o, 2 * j, w0), Wr(o, 2 * j + 1, w1);
    }
    out_gprs = num_gprs + 1;
    res.splits = static_cast<int>(ns);
    return res;
}

} // namespace GX2
