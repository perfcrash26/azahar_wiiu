// Copy of gxlab guests/3ds/i9/picavs.cpp at d2f6961 (branch citra-b2gs), tested there (guests/3ds/i9/i9test.cpp): change it there, then copy (tabs to 4 spaces).
// PICA200 vertex program -> R700 operations (see picavs.h).
#include "picavs.h"

#include <cstring>

namespace i9 {

using namespace r700;
#define MUT(n) R700_MUT(n) // planted bugs (backend.h), see i9test.cpp

namespace {
enum PicaOp : u32 {
    P_ADD = 0x00, P_DP3 = 0x01, P_DP4 = 0x02, P_DPH = 0x03, P_EX2 = 0x05, P_LG2 = 0x06, P_MUL = 0x08, P_SGE = 0x09, P_SLT = 0x0A, P_FLR = 0x0B,
    P_MAX = 0x0C, P_MIN = 0x0D, P_RCP = 0x0E, P_RSQ = 0x0F, P_MOVA = 0x12, P_MOV = 0x13, P_DPHI = 0x18, P_SGEI = 0x1A, P_SLTI = 0x1B,
    P_BREAK = 0x20, P_NOP = 0x21, P_END = 0x22, P_BREAKC = 0x23, P_CALL = 0x24, P_CALLC = 0x25, P_CALLU = 0x26, P_IFU = 0x27, P_IFC = 0x28, P_LOOP = 0x29,
    P_EMIT = 0x2A, P_SETEMIT = 0x2B, P_JMPC = 0x2C, P_JMPU = 0x2D, P_CMP = 0x2E, P_CMP2 = 0x2F, P_MADI = 0x30, P_MAD = 0x38,
};
constexpr u32 kOne = 0x3F800000, kNoLabel = 0xFFFFFFFF;
constexpr u32 kPicaBlock = 0, kGsBlock = 2, kUniInt = 1, kUniFloat = 5;  // vs_pica_data / gs_pica_data in vec4s: b, i[4], f[96]
constexpr u32 kPicaFetchBuffer = 128, kFirstVarying = 138;
constexpr u32 kMaxVisits = 4096, kMaxCalls = 12, kMaxNest = 32;

inline u32 Opcode(u32 w) { return w >> 26; }
inline u32 FlowDest(u32 w) { return w >> 10 & 0xFFF; }
inline u32 FlowNum(u32 w) { return w & 0xFF; }
inline Src Uni(u32 block, u32 index, u32 chan) { return Src{u16(kUni | block << 8 | index), u8(chan)}; }
inline Src Neg(Src s) { s.neg ^= 1; return s; }
inline Src Abs(Src s) { s.abs = 1; s.neg = 0; return s; }
constexpr Src K0{SEL_0}, K1{SEL_1}, KLit{SEL_LIT};
inline bool SameReg(const Src &a, const Src &b) { return a.sel == b.sel && a.chan == b.chan; }
inline u32 Mask(u32 desc) { return (desc >> 3 & 1) | (desc >> 1 & 2) | (desc << 1 & 4) | (desc << 3 & 8); }  // bit i = component i
}  // namespace

// ------------------------------------------------------------------------------------------------ registers
// registers the program can reach (over-approximation: linear walk of every reachable range)
void Compiler::Scan() {
    struct R { u32 b, e; } st[256];
    const u32 most = dispatch_ ? 256 : 64;  // vsloop: every call and jump target of the program can be pending
    u32 seen[128] = {}, n = 0;
    st[n++] = {in_->mainOffset, in_->codeWords};
    const auto src = [&](u32 r) {
        if (r < 16) inputs_ |= 1u << r;
        else if (r < 32) temps_ |= 1u << (r - 16);
    };
    const auto dst = [&](u32 d) { if (d >= 16 && d < 32) temps_ |= 1u << (d - 16); };
    while (n) {
        R r = st[--n];
        for (u32 pc = r.b; pc < r.e && pc < in_->codeWords && pc < 4096; pc++) {
            if (seen[pc >> 5] >> (pc & 31) & 1) break;
            seen[pc >> 5] |= 1u << (pc & 31);
            const u32 w = in_->code[pc], op = Opcode(w);
            if (op >= P_MADI) {
                const bool inv = op < P_MAD;
                src(w >> 17 & 31);
                if (inv) { src(w >> 12 & 31); src(w >> 5 & 127); }
                else { src(w >> 10 & 127); src(w >> 5 & 31); }
                dst(w >> 24 & 31);
                usesAddr_ |= (w >> 22 & 3) != 0;
            } else if (op < 0x20 || op == P_CMP || op == P_CMP2) {
                const bool one = op == P_EX2 || op == P_LG2 || op == P_FLR || op == P_RCP || op == P_RSQ || op == P_MOV || op == P_MOVA;
                if (op == P_DPHI || op == P_SGEI || op == P_SLTI) { src(w >> 14 & 31); src(w >> 7 & 127); }
                else { src(w >> 12 & 127); if (!one) src(w >> 7 & 31); }
                if (op < 0x20 && op != P_MOVA) dst(w >> 21 & 31);
                usesAddr_ |= (w >> 19 & 3) != 0;
            } else if (dispatch_ && (op == P_CALL || op == P_CALLC || op == P_CALLU || op == P_JMPC || op == P_JMPU)) {
                // vsloop: also every jump target (jumps back reach code a linear walk does not); a range already
                // walked from its start is not pushed again
                const u32 d = FlowDest(w);
                if (d >= in_->codeWords || d >= 4096 || (seen[d >> 5] >> (d & 31) & 1)) continue;
                if (n == most) { Fail("too many calls"); return; }
                st[n++] = {d, op == P_JMPC || op == P_JMPU ? in_->codeWords : d + FlowNum(w)};
            } else if (op == P_CALL || op == P_CALLC || op == P_CALLU) {
                if (n == most) { Fail("too many calls"); return; }
                st[n++] = {FlowDest(w), FlowDest(w) + FlowNum(w)};
            } else if (op == P_END) {
                // code after an END is reached by jumps and IF sides only: keep walking, it costs nothing but a register
                if (pc + 1 >= r.e || r.b == in_->mainOffset) {
                    bool more = false;
                    for (u32 k = in_->mainOffset; k < pc && !more; k++) {
                        const u32 o = Opcode(in_->code[k]);
                        if (o >= P_CALL && o <= P_JMPU && o != P_EMIT && o != P_SETEMIT && FlowDest(in_->code[k]) + FlowNum(in_->code[k]) * (o != P_JMPC && o != P_JMPU) > pc) more = true;
                    }
                    if (!more) break;
                }
            }
        }
    }
}

Src Compiler::Tmp() {
    const u32 i = scratchAt_++ % (scratchN_ * 4);
    return Src{u16(scratch_ + i / 4), u8(i & 3)};
}
void Compiler::To(Src d, u16 op, Src a, Src b, Src c, u32 lit) { b_.Add(op, d.sel, d.chan, a, b, c, lit); }
Src Compiler::Put(u16 op, Src a, Src b, Src c, u32 lit) {
    const Src t = Tmp();
    To(t, op, a, b, c, lit);
    return t;
}
Src Compiler::NewFlag() {
    const u32 i = flagNext_++;
    if (i >= 8) { Fail("too many jump labels"); return Src{u16(flagBase_), 0}; }
    return Src{u16(flagBase_ + i / 4), u8(i & 3)};
}

// ------------------------------------------------------------------------------------------------ operands
// the components in `comps` (destination positions) of a source register, swizzled and negated
void Compiler::Source(u32 reg, u32 areg, u32 desc, int which, u32 comps, Src v[4]) {
    const u32 shift = which == 0 ? 5 : which == 1 ? 14 : 23;
    const bool neg = desc >> (which == 0 ? 4 : which == 1 ? 13 : 22) & 1;
    u8 sel[4];
    for (int i = 0; i < 4; i++) sel[i] = desc >> (shift + 2 * (3 - i)) & 3;
    u32 gpr = 0;
    if (reg >= 32 && areg) {
        // f[min(i, 95)] through a fetch, then 1.0 where i > 95 (never a branch); i = (base + offset) & 127
        const u32 base = reg - 32;
        u32 k = 0;
        while (k < fetchN_ && !(fetch_[k].base == int(base) && fetch_[k].areg == areg)) k++;
        if (k == fetchN_) {
            k = fetchAt_++ % fetchN_;
            Src off = addr_[areg - 1];
            if (areg == 3) {  // the loop counter is kept as it is; a0 is range-checked when written
                const Src hi = Put(ADD_INT, off, KLit, {}, 128);
                const Src out = Put(AND_INT, hi, KLit, {}, 0xFFFFFF00);
                off = Put(CNDE_INT, out, off, K0);
            }
            const Src sum = base ? Put(ADD_INT, off, KLit, {}, base) : off;
            const Src idx = Put(AND_INT, sum, KLit, {}, 127);
            const Src lim = Put(MIN_INT, idx, KLit, {}, 95);
            const Src in = Put(SETGT_INT, KLit, idx, {}, 96);
            const Src at = Put(ADD_INT, lim, KLit, {}, kUniFloat);
            b_.Fetch(int(fetchGpr_ + k), 15, at.sel, at.chan, kPicaFetchBuffer + block_);
            fetch_[k].base = int(base);
            fetch_[k].areg = u8(areg);
            fetch_[k].sel = 0;
            for (u32 c = 0; c < 4; c++) {
                const Src d{u16(fetchGpr_ + k), u8(c)};
                To(d, CNDE_INT, in, MUT(22) ? K0 : K1, d);
            }
        }
        gpr = fetchGpr_ + k;
    } else if (reg < 16) {
        gpr = srcIn_[reg];
    } else if (reg < 32) {
        gpr = tmpGpr_[reg - 16];
    }
    for (int i = 0; i < 4; i++) {
        if (!(comps >> i & 1)) continue;
        v[i] = reg >= 32 && !areg ? Uni(block_, kUniFloat + reg - 32, sel[i]) : Src{u16(gpr), sel[i]};
        v[i].neg = neg && !(MUT(21) && which == 1);
    }
}

bool Compiler::Dest(u32 dst, Src d[4]) {
    u32 g;
    if (dst < 16) {
        if (in_->outputMap[dst] >= in_->numOutputs) return false;
        g = dstOut_[in_->outputMap[dst]];
    } else {
        g = tmpGpr_[dst - 16];
    }
    for (int i = 0; i < 4; i++) d[i] = Src{u16(g), u8(i)};
    return true;
}

// one operation per component, as if all sources were read before any component is written
void Compiler::PerComp(u32 mask, const Src d[4], u16 op, const Src *a, const Src *b, const Src *c) {
    Src late[4];
    u32 left = mask, viaTmp = 0;
    const auto reads = [&](int i, const Src &r) {
        return SameReg(a[i], r) || (b && SameReg(b[i], r)) || (c && SameReg(c[i], r));
    };
    while (left) {
        int pick = -1;
        for (int i = 0; i < 4 && pick < 0; i++) {
            if (!(left >> i & 1)) continue;
            bool ok = true;
            for (int k = 0; k < 4; k++)
                if (k != i && (left >> k & 1) && reads(k, d[i]) && !MUT(24)) ok = false;
            if (ok) pick = i;
        }
        const bool tmp = pick < 0;
        if (tmp) pick = __builtin_ctz(left);
        const Src to = tmp ? Tmp() : d[pick];
        To(to, op, a[pick], b ? b[pick] : Src{}, c ? c[pick] : Src{});
        if (tmp) { late[pick] = to; viaTmp |= 1u << pick; }
        left &= ~(1u << pick);
    }
    for (int i = 0; i < 4; i++)
        if (viaTmp >> i & 1) To(d[i], MOV, late[i]);
}

// a factor for a later MULADD: the register itself, or a copy when this instruction overwrites it (dead code if no ADD takes it)
Src Compiler::Kept(const Src &v, const Src d[4], u32 mask) {
    if (!fused || !IsGpr(v.sel) || v.sel != d[0].sel || !(mask >> v.chan & 1)) return v;
    Src t = Put(MOV, Src{v.sel, v.chan});
    t.neg = v.neg;
    return t;
}

// ------------------------------------------------------------------------------------------------ instructions
void Compiler::Arith(u32 w) {
    const u32 op = Opcode(w), desc = Desc(w & 127), areg = w >> 19 & 3;
    const bool inv = op == P_DPHI || op == P_SGEI || op == P_SLTI;
    const u32 r1 = inv ? w >> 14 & 31 : w >> 12 & 127, r2 = inv ? w >> 7 & 127 : w >> 7 & 31;
    const u32 mask = Mask(desc);
    Src a[4], b[4], d[4];
    if (op == P_CMP || op == P_CMP2) {
        Source(r1, areg, desc, 0, 3, a);
        Source(r2, 0, desc, 1, 3, b);
        for (int i = 0; i < 2; i++) {
            switch (i ? w >> 21 & 7 : w >> 24 & 7) {
            case 0: To(cc_[i], SETE_DX10, a[i], b[i]); break;
            case 1: To(cc_[i], SETNE_DX10, a[i], b[i]); break;
            case 2: To(cc_[i], SETGT_DX10, b[i], a[i]); break;
            case 3: To(cc_[i], SETGE_DX10, b[i], a[i]); break;
            case 4: To(cc_[i], SETGT_DX10, a[i], b[i]); break;
            case 5: To(cc_[i], SETGE_DX10, a[i], b[i]); break;
            default: Fail("compare mode"); return;
            }
        }
        return;
    }
    if (op == P_MOVA) {
        Source(r1, areg, desc, 0, mask & 3, a);
        for (int i = 0; i < 2; i++) {
            if (!(mask >> i & 1)) continue;
            // a0 = int(x), 0 outside -128..127 (every use of a0 applies that rule)
            const Src t = Put(TRUNC, a[i]);
            const Src v = Put(FLT_TO_INT, t);
            const Src hi = Put(ADD_INT, v, KLit, {}, 128);
            const Src out = Put(AND_INT, hi, KLit, {}, 0xFFFFFF00);
            To(addr_[i], CNDE_INT, out, v, MUT(23) ? v : K0);
            for (FetchSlot &f : fetch_)
                if (f.areg == i + 1 && !MUT(25)) f.base = -1;
        }
        return;
    }
    if (op == 0x04 || op == 0x07 || op == 0x10 || op == 0x11 || (op >= 0x14 && op <= 0x17) || op == 0x19 || op >= 0x1C) { Fail("opcode"); return; }
    if (!Dest(w >> 21 & 31, d) || !mask) return;
    switch (op) {
    case P_ADD:
    case P_MUL:
    case P_MAX:
    case P_MIN:
    case P_SGE:
    case P_SGEI:
    case P_SLT:
    case P_SLTI: {
        Source(r1, inv ? 0 : areg, desc, 0, mask, a);
        Source(r2, inv ? areg : 0, desc, 1, mask, b);
        if (op == P_MUL && fused) {
            Src x[4], y[4];
            for (int i = 0; i < 4; i++) if (mask >> i & 1) { x[i] = Kept(a[i], d, mask); y[i] = Kept(b[i], d, mask); }
            PerComp(mask, d, MUL_IEEE, a, b, nullptr);
            for (int i = 0; i < 4; i++) if (mask >> i & 1) b_.IsProduct(d[i], x[i], y[i]);
            return;
        }
        const bool slt = op == P_SLT || op == P_SLTI;
        PerComp(mask, d, op == P_ADD ? ADD : op == P_MUL ? MUL_IEEE : op == P_MAX ? MAX_DX10 : op == P_MIN ? MIN_DX10 : slt || MUT(20) ? SETGT : SETGE, slt ? b : a, slt ? a : b, nullptr);
        return;
    }
    case P_FLR:
    case P_MOV:
        Source(r1, areg, desc, 0, mask, a);
        PerComp(mask, d, op == P_MOV ? MOV : FLOOR, a, nullptr, nullptr);
        return;
    case P_DP3:
    case P_DP4:
    case P_DPH:
    case P_DPHI: {
        const int n = op == P_DP3 ? 3 : 4;
        const bool h = op == P_DPH || op == P_DPHI;
        Source(r1, inv ? 0 : areg, desc, 0, h ? 7 : (1u << n) - 1, a);
        Source(r2, inv ? areg : 0, desc, 1, (1u << n) - 1, b);
        // ((x + y) + z) + w, as the interpreter and gx2_vs_nofma; DPH: a.w = 1, so w = b.w
        Src p[4], s;
        const auto same = [](const Src &x, const Src &y) { return SameReg(x, y) && x.neg == y.neg; };
        for (int i = 0; i < n; i++) {
            int k = 0;  // the same product twice (.xyzz): once
            while (k < i && !(same(a[k], a[i]) && same(b[k], b[i]))) k++;
            p[i] = h && i == 3 && !MUT(27) ? b[3] : k < i ? p[k] : Put(MUL_IEEE, a[i], b[i]);
        }
        s = p[0];
        for (int i = 1; i < n - 1; i++) s = Put(ADD, s, p[i]);
        if (fused && (mask & (mask - 1))) {  // once, then copied: a first write could destroy what the next would read
            s = Put(ADD, s, p[n - 1]);
            for (int i = 0; i < 4; i++)
                if (mask >> i & 1) To(d[i], MOV, s);
            return;
        }
        for (int i = 0; i < 4; i++)
            if (mask >> i & 1) To(d[i], ADD, s, p[n - 1]);
        return;
    }
    case P_RCP:
    case P_RSQ: {
        Source(r1, areg, desc, 0, 1, a);
        const Src t = Put(op == P_RCP ? RECIP_IEEE : RECIPSQRT_IEEE, a[0]);
        // written only where x != 0 / x > 0. The register may hold x itself: keep x then
        Src x = a[0];
        for (int i = 0; i < 4; i++)
            if ((mask >> i & 1) && SameReg(x, d[i]) && (mask & ~(1u << i))) { x = Put(MOV, x); break; }
        for (int i = 0; i < 4; i++) {
            if (!(mask >> i & 1)) continue;
            if (op == P_RCP) To(d[i], CNDE, x, d[i], t);
            else To(d[i], CNDGT, x, t, MUT(26) ? t : d[i]);
        }
        return;
    }
    case P_EX2:
    case P_LG2: {
        Source(r1, areg, desc, 0, 1, a);
        const Src t = Put(op == P_EX2 ? EXP_IEEE : LOG_CLAMPED, a[0]);
        for (int i = 0; i < 4; i++)
            if (mask >> i & 1) To(d[i], MOV, t);
        return;
    }
    default: Fail("opcode"); return;
    }
}

void Compiler::Mad(u32 w) {
    const bool inv = Opcode(w) < P_MAD;
    const u32 desc = Desc(w & 31), areg = w >> 22 & 3, mask = Mask(desc);
    Src a[4], b[4], c[4], d[4], p[4];
    if (!Dest(w >> 24 & 31, d) || !mask) return;
    Source(w >> 17 & 31, 0, desc, 0, mask, a);
    Source(inv ? w >> 12 & 31 : w >> 10 & 127, inv ? 0 : areg, desc, 1, mask, b);
    Source(inv ? w >> 5 & 127 : w >> 5 & 31, inv ? areg : 0, desc, 2, mask, c);
    for (int i = 0; i < 4; i++)
        if (mask >> i & 1) {
            const Src x = Kept(a[i], d, mask), y = Kept(b[i], d, mask);
            p[i] = Put(MUL_IEEE, a[i], b[i]);
            if (fused) b_.IsProduct(p[i], x, y);
        }
    PerComp(mask, d, ADD, p, c, nullptr);
}

Src Compiler::UniBool(u32 id) { return Put(AND_INT, Uni(block_, 0, 0), KLit, {}, 1u << id); }

Src Compiler::Cond(u32 w, bool &invert) {
    const bool ry = w >> 24 & 1, rx = w >> 25 & 1;
    invert = false;
    switch (w >> 22 & 3) {
    case 2: invert = !rx; return cc_[0];
    case 3: invert = !ry; return cc_[1];
    default: {
        const bool isAnd = (w >> 22 & 3) == 1;
        if (rx == ry) {  // both plain, or both inverted: !x && !y = !(x || y)
            invert = !rx;
            return Put(isAnd == rx ? AND_INT : OR_INT, cc_[0], cc_[1]);
        }
        const Src x = rx ? cc_[0] : Put(NOT_INT, cc_[0]), y = ry ? cc_[1] : Put(NOT_INT, cc_[1]);
        return Put(isAnd ? AND_INT : OR_INT, x, y);
    }
    }
}

// ------------------------------------------------------------------------------------------------ control flow
// Code [begin, end) at one nesting level. A forward jump to L opens a region "not jumping" up to L, or up to the end of
// the innermost open region / this level if L is further; the rest is guarded again by the jump's flag afterwards.
void Compiler::Range(u32 begin, u32 end, Sub &sub, u32 depth, bool inLoop) {
    u32 open[32], no = 0;  // ends of the open regions, innermost last
    u32 endGuard = begin;  // the END flag is guarded up to here
    if (depth > kMaxNest) { Fail("nesting too deep"); return; }
    const auto inner = [&](u32 l) { const u32 e = no ? open[no - 1] : end; return l < e ? l : e; };
    const auto region = [&](Src f, bool invert, u32 to) {
        if (no == 32) { Fail("too many jump regions"); return; }
        b_.If(f, invert);
        Mark();
        open[no++] = to;
    };
    u32 pc = begin;
    while (!b_.Failed()) {
        while (no && open[no - 1] == pc) { b_.EndIf(); Mark(); no--; }
        if (pc >= end) break;
        if (++visits_ > kMaxVisits) { Fail("program too long"); return; }
        // labels reached here are done; pending ones past here need a guard again
        if (endPending_ && endGuard <= pc) { endGuard = inner(kNoLabel); region(endFlag_, true, endGuard); }
        while (true) {
            Jump *best = nullptr;
            for (u32 i = 0; i < sub.n; i++) {
                Jump &j = sub.jumps[i];
                if (j.label > pc && j.guardedTo <= pc && (!best || j.label > best->label)) best = &j;
            }
            if (!best) break;
            best->guardedTo = inner(best->label);
            region(Src{best->gpr, best->chan}, true, best->guardedTo);
            if (b_.Failed()) return;
        }
        if (pc >= in_->codeWords) { Fail("runs past the program"); return; }
        const u32 w = in_->code[pc], op = Opcode(w), dst = FlowDest(w), num = FlowNum(w);
        out_->picaOps++;
        const u32 ends = ends_;
        u32 next = pc + 1;
        if (op >= P_MADI) { Mad(w); }
        else if (op < 0x20 || op == P_CMP || op == P_CMP2) { Arith(w); }
        else switch (op) {
        case P_NOP: break;
        case P_END: {
            if (inLoop || inDispatch_) { Fail("END in a loop"); return; }
            const bool last = depth == 0 && !no;
            if (!last) {
                endPending_ = true;
                ends_++;
                To(endFlag_, MOV, Src{SEL_M1_INT});
            }
            next = inner(kNoLabel);
            endGuard = next;
            if (last) { ended_ = true; return; }
            break;
        }
        case P_IFC:
        case P_IFU: {
            if (dst <= pc || dst + num > end) { Fail("IF range"); return; }
            bool inv = false;
            const Src c = op == P_IFC ? Cond(w, inv) : UniBool(w >> 22 & 15);
            b_.If(c, inv);
            Mark();
            if (num) forbid_[nf_++] = dst;
            Range(pc + 1, dst, sub, depth + 1, inLoop);
            if (num) {
                nf_--;
                for (u32 i = 0; i < sub.n; i++)
                    if (sub.jumps[i].label >= dst && sub.jumps[i].label < dst + num) { Fail("jump into an ELSE"); return; }
            }
            if (num) {
                b_.Else();
                Mark();
                Range(dst, dst + num, sub, depth + 1, inLoop);
            }
            b_.EndIf();
            Mark();
            next = dst + num;
            break;
        }
        case P_CALL:
        case P_CALLC:
        case P_CALLU: {
            if (dst + num > in_->codeWords) { Fail("CALL range"); return; }
            bool inv = false;
            if (op != P_CALL) {
                const Src c = op == P_CALLC ? Cond(w, inv) : UniBool(w >> 22 & 15);
                b_.If(c, inv);
                Mark();
            }
            if (++calls_ > kMaxCalls) { Fail("call depth"); return; }
            Sub s;
            s.begin = dst; s.end = dst + num;
            Range(dst, dst + num, s, depth + 1, inLoop);
            calls_--;
            if (op != P_CALL) { b_.EndIf(); Mark(); }
            break;
        }
        case P_LOOP: {
            if (dst <= pc || dst + 1 > end) { Fail("LOOP range"); return; }
            if (inLoop) { Fail("nested LOOP"); return; }
            const Src cnt = loopCnt_;
            const u32 id = kUniInt + (w >> 22 & 3);
            To(addr_[2], MOV, Uni(block_, id, 1));
            To(cnt, MOV, K0);
            b_.Loop();
            Mark();
            loops_++;
            forbid_[nf_++] = dst + 1;
            Range(pc + 1, dst + 1, sub, depth + 1, true);
            nf_--;
            // x + 1 runs; aL += z after each, the last one included
            To(addr_[2], ADD_INT, addr_[2], Uni(block_, id, 2));
            const Src done = Put(MUT(28) ? SETGT_INT : SETGE_INT, cnt, Uni(block_, id, 0));
            To(cnt, ADD_INT, cnt, Src{SEL_1_INT});
            b_.BreakIf(done, false);
            b_.EndLoop();
            Mark();
            next = dst + 1;
            break;
        }
        case P_JMPC:
        case P_JMPU: {
            if (dst <= pc) { Fail("backward jump"); return; }
            for (u32 i = 0; i < nf_; i++)
                if (forbid_[i] == dst) { Fail("jump to the end of an IF side or a loop body"); return; }
            if (dst > sub.end) { Fail("jump out of a subroutine"); return; }
            if (pc + 1 == end) { Fail("jump at the end of a scope"); return; }

            bool inv = false;
            const Src c = op == P_JMPC ? Cond(w, inv) : UniBool(w >> 22 & 15);
            if (op == P_JMPU) inv = (num & 1) && !MUT(29);
            if (dst == pc + 1) break;
            const u32 to = inner(dst);
            if (to == dst) {  // ends inside the innermost region: a plain IF
                region(c, !inv, dst);
                break;
            }
            if (inLoop || inDispatch_) { Fail("crossing jump in a loop"); return; }
            Jump *j = nullptr;
            for (u32 i = 0; i < sub.n; i++)
                if (sub.jumps[i].label == dst) j = &sub.jumps[i];
            if (!j) {
                if (sub.n == 16) { Fail("too many jump labels"); return; }
                j = &sub.jumps[sub.n++];
                const Src f = NewFlag();
                *j = Jump{dst, 0, u8(f.sel), f.chan};
            }
            // flag |= taken
            const Src f{j->gpr, j->chan};
            const Src t = inv ? Put(SETE_INT, c, K0) : Put(SETNE_INT, c, K0);
            To(f, OR_INT, f, t);
            j->guardedTo = to;
            region(f, true, to);
            break;
        }
        default: Fail(op == P_BREAK || op == P_BREAKC ? "BREAK" : op == P_EMIT || op == P_SETEMIT ? "EMIT" : "opcode"); return;
        }
        if (b_.Failed()) return;
        // a label or region end strictly inside what was just passed as one piece
        if (next > pc + 1 && op != P_END) {
            for (u32 i = 0; i < no; i++)
                if (open[i] > pc && open[i] < next) { Fail("label inside a block"); return; }
            for (u32 i = 0; i < sub.n; i++)
                if (sub.jumps[i].label > pc && sub.jumps[i].label < next && sub.jumps[i].guardedTo <= pc) { Fail("label inside a block"); return; }
        }
        if (ends_ != ends && op != P_END) endGuard = 0;  // an END inside it: the guard around this code was tested before
        pc = next;
    }
}

// ------------------------------------------------------------------------------------------------ vsloop: dispatch loop
// The main level from the entry: every instruction the program can reach there without entering an IF side, a loop body
// or a subroutine (those stay nested pieces), both ways at each jump. Labels: the entry, every jump target, the
// instruction after every jump. A label inside a nested piece cannot be a dispatch block.
const char *Compiler::Walk(u32 entry, u32 end, bool &back) {
    back = false;
    std::memset(main_, 0, sizeof main_);
    std::memset(label_, 0, sizeof label_);
    std::memset(nested_, 0, sizeof nested_);
    if (end > 4096 || entry >= end) return "program size";
    u32 n = 0;
    walk_[n++] = u16(entry);
    SetBit(label_, entry);
    const char *why = nullptr;
    while (n) {
        for (u32 pc = walk_[--n];;) {
            if (pc >= end) { why = "runs past the program"; break; }
            if (Bit(main_, pc)) break;
            SetBit(main_, pc);
            const u32 w = in_->code[pc], op = Opcode(w), dst = FlowDest(w), num = FlowNum(w);
            if (op == P_JMPC || op == P_JMPU) {
                if (dst >= end) { why = "jump past the program"; break; }
                back |= dst <= pc;
                SetBit(label_, dst);
                SetBit(label_, pc + 1);
                const u32 to[2] = {dst, pc + 1};
                for (const u32 t : to)
                    if (!Bit(main_, t) && n < 8192) walk_[n++] = u16(t);
                break;
            }
            if (op == P_END) break;
            u32 next = pc + 1;
            if (op == P_IFC || op == P_IFU) {
                if (dst <= pc || dst + num > end) { why = "IF range"; break; }
                next = dst + num;
            } else if (op == P_LOOP) {
                if (dst <= pc || dst + 1 > end) { why = "LOOP range"; break; }
                next = dst + 1;
            }
            for (u32 k = pc + 1; k < next; k++) SetBit(nested_, k);
            pc = next;
        }
    }
    for (u32 pc = 0; pc < end && !why; pc++)
        if (Bit(label_, pc) && Bit(nested_, pc)) why = "jump into an IF side or a loop body";
    return why;
}

// LOOP { IF (pc == L) { code from L to the next label, jump or END } ... BREAK IF pc == -1 }: a block ends by setting pc
// to the next label (fall-through), a jump's target or the next instruction, or -1 (END). Blocks run in program order, so
// forward jumps and fall-throughs go on in the same pass; a jump back takes one more pass (the hardware loop counts up to
// 4095 passes: GX2LoopVar 0x1000FFF). Inside a block the code is a Range at depth 1: no END or crossing jump in its
// nested pieces (not covered); a PICA LOOP is a loop inside the dispatch loop.
void Compiler::Dispatch(u32 entry, u32 end) {
    const Src pcr = pcReg_;
    To(pcr, MOV, KLit, {}, {}, entry);
    b_.Loop();
    Mark();
    loops_++;
    const auto isJump = [](u32 op) { return op == P_JMPC || op == P_JMPU; };
    for (u32 s = 0; s < end && !b_.Failed(); s++) {
        if (!Bit(label_, s) || !Bit(main_, s)) continue;
        b_.If(Put(SETE_INT, pcr, KLit, {}, s), false);
        Mark();
        for (u32 pc = s; !b_.Failed();) {
            if (pc != s && Bit(label_, pc)) { To(pcr, MOV, KLit, {}, {}, pc); break; }
            const u32 w = in_->code[pc], op = Opcode(w), dst = FlowDest(w), num = FlowNum(w);
            if (isJump(op)) {
                out_->picaOps++;
                if (dst == pc + 1) { To(pcr, MOV, KLit, {}, {}, pc + 1); break; }
                bool inv = false;
                const Src c = op == P_JMPC ? Cond(w, inv) : UniBool(w >> 22 & 15);
                if (op == P_JMPU) inv = num & 1;
                const Src taken = inv ? Put(SETE_INT, c, K0) : Put(SETNE_INT, c, K0);
                const Src to = Put(MOV, KLit, {}, {}, dst);
                To(pcr, CNDE_INT, taken, KLit, to, pc + 1);
                break;
            }
            if (op == P_END) { out_->picaOps++; To(pcr, MOV, Src{SEL_M1_INT}); break; }
            // a straight piece: up to the next label, jump or END (IF sides and loop bodies inside it)
            u32 q = pc;
            while (q < end && (q == pc || !Bit(label_, q))) {
                const u32 v = in_->code[q], o = Opcode(v);
                if (isJump(o) || o == P_END) break;
                q = o == P_IFC || o == P_IFU ? FlowDest(v) + FlowNum(v) : o == P_LOOP ? FlowDest(v) + 1 : q + 1;
            }
            if (q >= end) { Fail("runs past the program"); return; }
            Sub sub;
            sub.begin = pc; sub.end = q;
            inDispatch_ = true;  // a PICA LOOP inside is allowed (it nests in the dispatch loop), an END or crossing jump not
            Range(pc, q, sub, 1, false);
            inDispatch_ = false;
            pc = q;
        }
        b_.EndIf();
        Mark();
    }
    b_.BreakIf(Put(SETE_INT, pcr, Src{SEL_M1_INT}), false);
    b_.EndLoop();
    Mark();
}

}  // namespace i9

// ------------------------------------------------------------------------------------------------ whole program
namespace i9 {

void Compiler::Emit() {
    // the generator's EmitVtx: SanitizeVertex, flip_viewport, -z, min(abs(color), 1), and the seven varyings, always all
    const auto sem = [&](int s) -> Src {
        const u32 a = in_->semAttr[s];
        return a < in_->numOutputs ? Src{result_[a], in_->semComp[s]} : K1;
    };
    const u32 pos = fetchGpr_, col = scratch_;  // free here: scratch values are gone, fetched ones too
    const auto at = [](u32 g, u32 c) { return Src{u16(g), u8(c)}; };
    const Src y = sem(1), z = sem(2), w = sem(3);
    const Src rw = Put(RECIP_IEEE, w);
    const Src ndc = Put(MUL_IEEE, z, rw);
    // 0 < ndc < 0.000001: z = 0; -1.00001 < ndc < -1: z = -w; exported z is -z
    const Src a0 = Put(SETGT_DX10, ndc, K0), a1 = Put(SETGT_DX10, KLit, ndc, {}, 0x358637BD);
    const Src b0 = Put(SETGT_DX10, KLit, ndc, {}, 0xBF800000), b1 = Put(SETGT_DX10, ndc, KLit, {}, 0xBF800054);
    const Src tiny = Put(AND_INT, a0, a1), near1 = Put(AND_INT, b0, b1);
    const Src z1 = Put(CNDE_INT, tiny, z, K0);
    const Src nz = Put(MOV, Neg(z1));
    const Src fy = Put(MOV, Neg(y));
    const Src flip = Put(SETNE_INT, Uni(1, 0, 1), K0);
    To(at(pos, 0), MOV, sem(0));
    To(at(pos, 1), CNDE_INT, flip, y, fy);
    To(at(pos, 2), CNDE_INT, near1, nz, MUT(30) ? nz : w);
    To(at(pos, 3), MOV, w);
    Export e[8];
    u32 n = 0;
    const auto param = [&](const Src v[4]) {  // straight from one register when the components share it, else gathered
        Export &x = e[n];
        x.type = EXP_PARAM; x.base = u8(n); x.gpr = 0;
        int g = -1;
        bool one = true;
        for (int c = 0; c < 4; c++)
            if (IsGpr(v[c].sel)) { if (g < 0) g = v[c].sel; else one &= g == v[c].sel; }
        if (!one) g = int(gather_ + n);
        for (int c = 0; c < 4; c++) {
            if (IsGpr(v[c].sel)) {
                if (!one) To(at(u32(g), u32(c)), MOV, v[c]);
                x.sel[c] = one ? v[c].chan : u8(c);
            } else x.sel[c] = v[c].sel == K1.sel ? 5 : 7;
        }
        if (g >= 0) x.gpr = u8(g);
        n++;
    };
    constexpr Src none{SEL_0};
    const Src quat[4] = {sem(4), sem(5), sem(6), sem(7)};
    Src color[4];
    for (int c = 0; c < 4; c++) {
        color[c] = sem(8 + c);
        if (IsGpr(color[c].sel)) { To(at(color_, u32(c)), MIN_DX10, Abs(color[c]), K1); color[c] = at(color_, u32(c)); }
    }
    (void)col;
    const Src t0[4] = {sem(12), sem(13), none, none}, t0w[4] = {sem(16), none, none, none}, t1[4] = {sem(14), sem(15), none, none},
              t2[4] = {sem(22), sem(23), none, none}, view[4] = {sem(18), sem(19), sem(20), none};
    param(quat); param(color); param(t0); param(t0w); param(t1); param(t2); param(view);  // CafeGLSL's order
    e[n++] = Export{EXP_POS, 60, u8(pos), {0, 1, 2, 3}};

    const char *why = b_.Assemble(e, n, firstFree_, out_->prog);
    if (why) { Fail(why); return; }
    // register values: the form CafeGLSL gives every program with these seven varyings
    VsRegs &r = out_->regs;
    std::memset(&r, 0, sizeof r);
    r.sq_pgm_resources_vs = out_->prog.gprs | out_->prog.stack << 8;
    r.spi_vs_out_config = (n - 2) << 1;
    r.num_spi_vs_out_id = (n - 1 + 3) / 4;
    for (u32 k = 0; k < 10; k++) {
        u32 v = 0;
        for (u32 c = 0; c < 4; c++) v |= (4 * k + c < n - 1 ? kFirstVarying + 4 * k + c : 0xFF) << (8 * c);
        r.spi_vs_out_id[k] = v;
    }
    r.sq_vtx_semantic_clear = 0xFFFFFFFF;
    for (u32 k = 0; k < 32; k++) r.sq_vtx_semantic[k] = 0xFF;
    for (u32 k = 0; k < 16; k++)
        if (inputs_ >> k & 1) { r.sq_vtx_semantic[inGpr_[k] - 1] = k; if (inGpr_[k] > r.num_sq_vtx_semantic) r.num_sq_vtx_semantic = inGpr_[k]; }
    r.vgt_vertex_reuse_block_cntl = 14;
    r.vgt_hos_reuse_depth = 16;
}

const char *Compiler::Compile(const VsInput &in, VsOutput &out) {
    if (in.sanitizeMul) return "accurate multiply";
    if (in.geometryShader) return "geometry shader";
    if (in.clipPlanes) return "clip planes";
    if (in.mainOffset >= in.codeWords) return "bad program";
    gs_ = nullptr;
    return Body(in, out);
}

const char *Compiler::CompileGs(const VsInput &in, const GsInput &gs, VsOutput &out, GsTopology &topo) {
    if (in.sanitizeMul) return "accurate multiply";
    if (in.clipPlanes) return "clip planes";
    if (in.mainOffset >= in.codeWords) return "bad program";
    if (const char *why = GsCheck(in, gs, topo)) return why;
    gs_ = &gs;
    const char *why = Body(in, out);
    gs_ = nullptr;
    return why;
}

const char *Compiler::Body(const VsInput &in, VsOutput &out) {
    in_ = &in; out_ = &out;
    srcIn_ = inGpr_; dstOut_ = result_ = outGpr_; block_ = kPicaBlock;
    b_.Reset(fused);  // (again below with the larger limits for a dispatch loop)
    inputs_ = temps_ = 0;
    usesAddr_ = endPending_ = false;
    visits_ = calls_ = ends_ = flagNext_ = scratchAt_ = fetchAt_ = nf_ = 0;
    out.picaOps = 0;
    for (FetchSlot &f : fetch_) f.base = -1;
    // vsloop: a jump back at the main level makes it a dispatch loop (Walk, Dispatch); otherwise nothing changes
    dispatch_ = inDispatch_ = false;
    if (loops) {
        bool back = false;
        const char *why = Walk(in.mainOffset, in.codeWords, back);
        if (back && why) return why;
        dispatch_ = back;
        if (dispatch_) b_.Reset(fused, true);  // the whole uber-shader from every entry: larger limits
    }
    Scan();
    if (b_.Failed()) return b_.Failed();
    if (gs_) temps_ |= gsTemps_;  // GS temporaries reuse the VS's registers: written before read (GsCheck)

    // fixed register map: R0 (vertex id), inputs, temporaries, outputs, condition / address / loop, jump flags, the
    // exported position and color, gathered varyings, fetched uniforms, scratch
    gpr_ = 1;
    for (u32 k = 0; k < 16; k++) if (inputs_ >> k & 1) { inGpr_[k] = u8(k + 1); gpr_ = k + 2; }  // attribute location k in R(k + 1), as CafeGLSL
    firstFree_ = gpr_;
    for (u32 k = 0; k < 16; k++) if (temps_ >> k & 1) tmpGpr_[k] = u8(gpr_++);
    for (u32 k = 0; k < in.numOutputs; k++) outGpr_[k] = u8(gpr_++);
    if (gs_) {
        // GS inputs = VS outputs by the input map; the GS's output banks (one when it emits once); the outputs of the corner
        std::memset(gsIn_, 0, sizeof gsIn_);
        for (u32 a = 0; a < gs_->numInputs; a++) gsIn_[MUT(34) ? a : gs_->inputMap[a]] = outGpr_[a];
        for (u32 b = 0; b < (corners_ > 1 ? 2u : 1u); b++)
            for (u32 k = 0; k < gsv_.numOutputs; k++) bankGpr_[b][k] = u8(gpr_++);
        if (corners_ <= 1) std::memcpy(bankGpr_[1], bankGpr_[0], sizeof bankGpr_[0]);
        for (u32 k = 0; k < gsv_.numOutputs; k++) resGpr_[k] = u8(gpr_++);
    }
    const u32 state = gpr_++;
    cc_[0] = Src{u16(state), 0}; cc_[1] = Src{u16(state), 1};
    addr_[0] = Src{u16(state), 2}; addr_[1] = Src{u16(state), 3};
    const u32 state2 = gpr_++;
    addr_[2] = Src{u16(state2), 0}; loopCnt_ = Src{u16(state2), 1}; endFlag_ = Src{u16(state2), 2};
    flagBase_ = gpr_; gpr_ += 2;
    // fetched uniforms and scratch, reused for the exports at the end
    fetchGpr_ = gpr_; fetchN_ = usesAddr_ ? 6 : 1; gpr_ += fetchN_;
    scratch_ = gpr_; scratchN_ = 6; gpr_ += scratchN_;
    color_ = gpr_++;
    gather_ = gpr_; gpr_ += 7;

    // start values: registers (0, 0, 0, 1), the rest 0; unread ones are dropped as dead code
    const auto init = [&](u32 g) { for (u32 c = 0; c < 4; c++) b_.Add(MOV, int(g), int(c), c == 3 ? K1 : K0); };
    for (u32 k = 0; k < 16; k++) {
        if (temps_ >> k & 1) init(tmpGpr_[k]);
        if (!(inputs_ >> k & 1)) continue;
        const u32 g = inGpr_[k], lf = in.loadFlags[k];
        if (lf & (LF_SINT | LF_UINT))
            for (u32 c = 0; c < 4; c++) b_.Add(lf & LF_UINT ? UINT_TO_FLT : INT_TO_FLT, int(g), int(c), Src{u16(g), u8(c)});
        if (lf & LF_ZEROW) b_.Add(MOV, int(g), 3, K0);
        if (lf & LF_ONEW) b_.Add(MOV, int(g), 3, K1);
    }
    for (u32 k = 0; k < in.numOutputs; k++) init(outGpr_[k]);
    for (u32 g = state; g < flagBase_ + 2; g++)
        for (u32 c = 0; c < 4; c++) b_.Add(MOV, int(g), int(c), K0);

    Sub sub;
    sub.begin = in.mainOffset; sub.end = in.codeWords;
    pcReg_ = Src{u16(state2), 3};
    if (dispatch_) Dispatch(in.mainOffset, in.codeWords);
    else Range(in.mainOffset, in.codeWords, sub, 0, false);
    if (b_.Failed()) return b_.Failed();
    if (gs_) { GsBody(); if (b_.Failed()) return b_.Failed(); }
    Emit();
    out.inputs = inputs_;
    return b_.Failed();
}

// ------------------------------------------------------------------------------------------------ geometry shader
// Coverage and the emit simulation (see picavs.h): Azahar's GeometryEmitter writes the output registers of the current
// bank to slot vertex_id at each EMIT, a prim emit sends slots 0-2 to the assembler (winding: 1, 0, 2), the banks swap
const char *Compiler::GsCheck(const VsInput &in, const GsInput &gs, GsTopology &topo) {
    if (!gs.pointMode) return "GS not Point mode";
    if (gs.numInputs != in.numOutputs || !gs.numInputs) return "GS inputs per invocation != VS outputs";
    if (gs.mainOffset >= gs.codeWords) return "GS bad program";
    VsInput &v = gsv_;
    v = VsInput();
    v.code = gs.code; v.codeWords = gs.codeWords; v.swizzle = gs.swizzle; v.swizzleWords = gs.swizzleWords; v.mainOffset = gs.mainOffset;
    for (u32 r = 0; r < 16; r++) v.outputMap[r] = gs.outputMask >> r & 1 ? v.numOutputs++ : 16;
    std::memcpy(v.semAttr, gs.semAttr, sizeof v.semAttr); std::memcpy(v.semComp, gs.semComp, sizeof v.semComp);
    std::memset(v.loadFlags, 0, sizeof v.loadFlags);
    std::memset(need_, 0, sizeof need_);
    for (u32 s = 0; s < 24; s++)  // what Emit() reads
        if (s != 17 && s != 21 && gs.semAttr[s] < v.numOutputs) need_[gs.semAttr[s]] |= u8(1u << (gs.semComp[s] & 3));
    u16 loaded = 0;
    for (u32 a = 0; a < gs.numInputs && a < 16; a++) loaded |= u16(1u << (gs.inputMap[a] & 15));
    u32 tw[16] = {}, ow[2][16] = {}, slot[3] = {}, slotW = 0, bank = 0, e = 0, vid = 0, n = 0;
    bool set = false, prim = false, wind = false;
    gsTemps_ = 0;
    topo = GsTopology();
    const auto desc = [&](u32 i) { return i < gs.swizzleWords ? gs.swizzle[i] : 0; };
    // components of `reg` read through operand `which` at destination positions `pos`
    const auto reads = [&](u32 reg, u32 areg, u32 d, int which, u32 pos) -> const char * {
        if (areg) return "GS address register";
        const u32 shift = which == 0 ? 5 : which == 1 ? 14 : 23;
        u32 comps = 0;
        for (u32 i = 0; i < 4; i++) if (pos >> i & 1) comps |= 1u << (d >> (shift + 2 * (3 - i)) & 3);
        if (reg < 16) return loaded >> reg & 1 ? nullptr : "GS input not loaded";
        if (reg < 32) return (tw[reg - 16] & comps) == comps ? nullptr : "GS temp read before written";
        return nullptr;
    };
    const auto writes = [&](u32 dst, u32 mask, bool readsDst) -> const char * {  // RCP / RSQ keep the old value where x = 0
        if (dst >= 16) {
            if (readsDst && (tw[dst - 16] & mask) != mask) return "GS temp read before written";
            tw[dst - 16] |= mask;
            gsTemps_ |= u16(1u << (dst - 16));
            return nullptr;
        }
        const u32 a = v.outputMap[dst];
        if (a >= v.numOutputs) return nullptr;
        if (readsDst && (ow[bank][a] & mask) != mask) return "GS output read before written";
        ow[bank][a] |= mask;
        return nullptr;
    };
    for (u32 pc = gs.mainOffset;; pc++) {
        if (pc >= gs.codeWords) return "GS runs past the program";
        const u32 w = gs.code[pc], op = Opcode(w);
        const char *why = nullptr;
        if (op >= P_MADI) {
            const bool inv = op < P_MAD;
            const u32 d = desc(w & 31), mask = Mask(d), ar = w >> 22 & 3;
            why = reads(w >> 17 & 31, 0, d, 0, mask);
            if (!why) why = reads(inv ? w >> 12 & 31 : w >> 10 & 127, inv ? 0 : ar, d, 1, mask);
            if (!why) why = reads(inv ? w >> 5 & 127 : w >> 5 & 31, inv ? ar : 0, d, 2, mask);
            if (!why) why = writes(w >> 24 & 31, mask, false);
        } else if (op == P_MOVA) {
            why = "GS address register";
        } else if (op < 0x20 || op == P_CMP || op == P_CMP2) {
            if (op == 0x04 || op == 0x07 || op == 0x10 || op == 0x11 || (op >= 0x14 && op <= 0x17) || op == 0x19 || (op >= 0x1C && op < 0x20)) return "GS opcode";
            const bool inv = op == P_DPHI || op == P_SGEI || op == P_SLTI, cmp = op == P_CMP || op == P_CMP2;
            const bool one = op == P_EX2 || op == P_LG2 || op == P_RCP || op == P_RSQ, unary = one || op == P_MOV || op == P_FLR;
            const bool dp3 = op == P_DP3, dph = op == P_DPH || op == P_DPHI, dp = dp3 || dph || op == P_DP4;
            const u32 d = desc(w & 127), mask = Mask(d), ar = w >> 19 & 3;
            const u32 r1 = inv ? w >> 14 & 31 : w >> 12 & 127, r2 = inv ? w >> 7 & 127 : w >> 7 & 31;
            why = reads(r1, inv ? 0 : ar, d, 0, cmp ? 3 : one ? 1 : dp3 || dph ? 7 : dp ? 15 : mask);
            if (!why && !unary) why = reads(r2, inv ? ar : 0, d, 1, cmp ? 3 : dp3 ? 7 : dp ? 15 : mask);
            if (!why && !cmp) why = writes(w >> 21 & 31, mask, op == P_RCP || op == P_RSQ);
        } else if (op == P_END) {
            break;
        } else if (op == P_SETEMIT) {
            vid = w >> 24 & 3; prim = w >> 23 & 1; wind = w >> 22 & 1; set = true;
            if (vid == 3) why = "GS SETEMIT vertex id 3";
        } else if (op == P_EMIT) {
            if (!set) return "GS EMIT before SETEMIT";
            if (e == 8) return "GS more than 8 emits";
            for (u32 a = 0; a < v.numOutputs; a++)
                if (need_[a] & ~ow[bank][a]) return "GS output read before written";
            slot[vid] = MUT(37) && e ? e - 1 : e;
            slotW |= 1u << vid;
            if (prim) {
                if (slotW != 7) return "GS prim emit with unwritten slots";
                const bool wd = wind && !MUT(35);
                topo.index[n++] = u8(slot[wd ? 1 : 0]); topo.index[n++] = u8(slot[wd ? 0 : 1]); topo.index[n++] = u8(slot[2]);
            }
            e++;
            bank ^= 1;
        } else if (op != P_NOP) {
            why = op == P_BREAK || op == P_BREAKC || (op >= P_CALL && op <= P_LOOP) || op == P_JMPC || op == P_JMPU ? "GS flow control" : "GS opcode";
        }
        if (why) return why;
    }
    if (!n) return "GS without triangles";
    topo.corners = u8(e); topo.numIndices = u8(n);
    corners_ = e;
    return nullptr;
}

// the GS after the VS, straight line: each EMIT e takes the current bank's outputs where the corner (R0.x) is e
void Compiler::GsBody() {
    endPending_ = ended_ = false;  // an END of the VS does not stop the GS
    Mark();
    in_ = &gsv_; srcIn_ = gsIn_; result_ = resGpr_; block_ = MUT(33) ? kPicaBlock : kGsBlock;
    u32 bank = 0, e = 0;
    dstOut_ = bankGpr_[0];
    for (u32 pc = gsv_.mainOffset; pc < gsv_.codeWords && !b_.Failed(); pc++) {
        const u32 w = gsv_.code[pc], op = Opcode(w);
        out_->picaOps++;
        if (op >= P_MADI) Mad(w);
        else if (op < 0x20 || op == P_CMP || op == P_CMP2) Arith(w);
        else if (op == P_END) break;
        else if (op == P_EMIT) {
            const Src sel = e ? Put(SETE_INT, Src{0, 0}, KLit, {}, MUT(31) ? e + 1 : e) : Src{};
            for (u32 a = 0; a < gsv_.numOutputs; a++)
                for (u32 c = 0; c < 4; c++) {
                    if (!(need_[a] >> c & 1)) continue;
                    const Src cur{bankGpr_[bank][a], u8(c)}, res{resGpr_[a], u8(c)};
                    if (!e) To(res, MOV, cur);
                    else if (MUT(36)) To(res, CNDE_INT, sel, cur, res);
                    else To(res, CNDE_INT, sel, res, cur);
                }
            e++;
            if (!MUT(32)) bank ^= 1;
            dstOut_ = bankGpr_[bank];
        }
        // NOP, SETEMIT: no code (GsCheck made the index list)
    }
}

}  // namespace i9
