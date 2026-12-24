// Copy of gxlab core/r700/backend.cpp at d2f6961 (branch citra-b2gs), tested there (guests/3ds/i9/i9test.cpp): change it there, then copy (tabs to 4 spaces).
// R700 vertex program back end (see backend.h).
#include "backend.h"

#include <cstring>

namespace r700 {

#ifdef AZAHAR_R700_MUTANTS
int gMutant = 0;
#endif
#define MUT(n) R700_MUT(n) // planted bugs (backend.h), see guests/3ds/i9/i9test.cpp

namespace {
inline bool IsUni(u32 sel) { return sel >= kUni; }
inline u32 UniLine(u32 sel) { return ((sel >> 8 & 3) << 4) | (sel >> 4 & 15); }
inline u32 Reg(u32 gpr, u32 chan) { return gpr * 4 + chan; }
inline bool IsMarker(u32 op) { return op >= IR_IF && op != IR_FETCH; }

struct Live {
    uint64_t w[8];
    bool Get(u32 r) const { return w[r >> 6] >> (r & 63) & 1; }
    void Set(u32 r) { w[r >> 6] |= 1ull << (r & 63); }
    void Clear(u32 r) { w[r >> 6] &= ~(1ull << (r & 63)); }
    void Or(const Live &o) { for (int i = 0; i < 8; i++) w[i] |= o.w[i]; }
};
inline void AddReads(const Op &o, Live &l) {
    const int n = o.op >= IR_IF ? 1 : NumSrc(o.op);
    for (int k = 0; k < n; k++)
        if (IsGpr(o.src[k].sel)) l.Set(Reg(o.src[k].sel, o.src[k].chan));
}
}  // namespace

void Builder::Reset(bool fuse, bool big) {
    const u32 div = big ? 1 : 2;
    maxOps_ = kMaxOps / div; maxGroups_ = kMaxGroups / div; maxClauses_ = kMaxClauses / div; maxCf_ = kMaxCf / div;
    maxRanges_ = kMaxRanges / div; maxBody_ = kMaxGroups * 8 / div;
    fuse_ = fuse;
    std::memset(version_, 0, sizeof version_);
    std::memset(static_cast<void *>(product_), 0, sizeof product_);
    std::memset(value_, 0, sizeof value_);
    sums_ = 0;
    region_[0] = 0; regions_ = regionDepth_ = loopFrom_ = 0;
    n_ = ng_ = nc_ = ncf_ = nb_ = 0;
    fail_ = nullptr;
    stamp_ = 0;
    labelAtEnd_ = false;
    push_ = loop_ = 0; maxStack_ = 1;
    st_ = Stats();
    std::memset(lastWrite_, 0, sizeof lastWrite_);
    std::memset(lastRead_, 0, sizeof lastRead_);
    std::memset(lvStamp_, 0, sizeof lvStamp_);
}

// ------------------------------------------------------------------------------------------------ MULADD
void Builder::Defined(int dst, u32 mask) {
    for (u32 c = 0; c < 4; c++)
        if (mask >> c & 1) version_[Reg(u32(dst), c)]++;
}
void Builder::IsProduct(const Src &dst, const Src &a, const Src &b) {
    if (!fuse_ || a.abs || b.abs || a.sel == SEL_LIT || b.sel == SEL_LIT) return;
    const auto ver = [&](const Src &s) { return IsGpr(s.sel) ? version_[Reg(s.sel, s.chan)] : 0u; };
    product_[Reg(dst.sel, dst.chan)] = {a, b, ver(a), ver(b), ver(dst), regionDepth_, region_[regionDepth_]};
}
// s is a product whose factors still stand, computed on every path to here and in this loop
bool Builder::Holds(const Src &s, Product &p) const {
    if (!fuse_ || !IsGpr(s.sel) || s.abs) return false;
    p = product_[Reg(s.sel, s.chan)];
    const auto same = [&](const Src &x, u32 v) { return !IsGpr(x.sel) || version_[Reg(x.sel, x.chan)] == v; };
    if (!p.vd || !same(s, p.vd) || !same(p.a, p.va) || !same(p.b, p.vb)) return false;
    if (p.depth < loopFrom_ || p.depth > regionDepth_ || region_[p.depth] != p.region) return false;
    p.a.neg ^= s.neg;
    return true;
}

Op &Builder::Add(u16 op, int dst, int dchan, Src a, Src b, Src c, u32 lit) {
    if (n_ >= maxOps_) Fail("too many operations");
    const u32 at = n_ < maxOps_ ? n_++ : kMaxOps;
    Op &o = ops_[at];
    o = Op();
    o.op = op;
    o.dst = u8(dst < 0 ? 0 : dst);
    o.dchan = u8(dchan);
    o.write = dst >= 0;
    o.src[0] = a; o.src[1] = b; o.src[2] = c;
    o.lit = lit;
    if (!fuse_) return o;
    const auto val = [&](const Src &s) { return IsGpr(s.sel) ? value_[Reg(s.sel, s.chan)] : u16(0); };
    srcValue_[at][0] = val(a); srcValue_[at][1] = val(b); srcValue_[at][2] = val(c);
    Product p[2];
    const bool hold[2] = {(op == ADD || op == MOV) && Holds(a, p[0]), op == ADD && Holds(b, p[1])};
    if (op == ADD && (hold[0] || hold[1]) && !a.abs && !b.abs && sums_ < kMaxSums) {
        Sum &s = sum_[sums_++];
        s.op = u16(at);
        for (int k = 0; k < 2; k++) { s.mul[k] = hold[k] ? srcValue_[at][k] : 0; s.a[k] = p[k].a; s.b[k] = p[k].b; }
    }
    if (dst >= 0) {
        Defined(dst, 1u << dchan);
        const Src d{u16(dst), u8(dchan)};
        value_[Reg(d.sel, d.chan)] = op == MOV && val(a) && !a.abs ? srcValue_[at][0] : u16(at + 1);
        const auto own = [&](const Src &x) { return x.sel == d.sel && x.chan == d.chan; };
        if (op == MOV && hold[0] && !own(p[0].a) && !own(p[0].b)) IsProduct(d, p[0].a, p[0].b);
        else if (op == MUL_IEEE && !own(a) && !own(b)) IsProduct(d, a, b);
    }
    return o;
}
// ADD -> MULADD_IEEE where CafeGLSL has it: every use of the product is an ADD. "x > 0" on a sum counts for both its terms: Mesa makes
// it a > -b. Uses are followed along the program text; where paths join that can be off, which costs equal bits, not correctness.
void Builder::Fuse(const Export *exports, u32 numExports) {
    if (!fuse_ || !sums_) return;
    constexpr u8 kUsed = 1, kOther = 2, kTested = 4;
    std::memset(uses_, 0, n_ + 1);
    for (u32 i = 0; i < numExports; i++)
        for (int c = 0; c < 4; c++)
            if (exports[i].sel[c] < 4) uses_[value_[Reg(exports[i].gpr, exports[i].sel[c])]] |= kUsed | kOther;
    for (u32 i = n_; i-- > 0;) {
        const Op &o = ops_[i];
        const u8 u = uses_[i + 1];
        if (o.op < IR_IF && (!u || o.op == MOV)) continue;
        for (int k = 0; k < 3; k++)
            if (const u16 v = srcValue_[i][k]) uses_[v] |= o.op == ADD ? (u & kTested ? kUsed | kOther : kUsed) : o.op == CNDGT && !k ? kUsed | kOther | kTested : kUsed | kOther;
    }
    for (u32 k = 0; k < sums_; k++) {
        const Sum &s = sum_[k];
        int w = -1;  // a product with a minus is tried last: to Mesa it is neg(a * b), not a product
        for (int t = 0; t < 4 && w < 0; t++) {
            const int x = t & 1;
            if (s.mul[x] && !(uses_[s.mul[x]] & kOther) && (s.a[x].neg ^ s.b[x].neg) == t >> 1) w = x;
        }
        if (w < 0) continue;
        Op &o = ops_[s.op];
        const Src other = o.src[1 - w];
        o.op = MULADD_IEEE;
        o.src[0] = s.a[w]; o.src[1] = s.b[w]; o.src[2] = other;
    }
}
// regions: an IF side or a loop body each gets a number; a value counts only where its region is still open
void Builder::If(Src cond, bool invert) {
    Add(IR_IF, -1, 0, cond).invert = invert;
    if (regionDepth_ + 1u >= kMaxDepth) { Fail("control flow too deep"); return; }
    region_[++regionDepth_] = ++regions_;
}
void Builder::Else() { Add(IR_ELSE, -1, 0); region_[regionDepth_] = ++regions_; }
void Builder::EndIf() { Add(IR_ENDIF, -1, 0); if (regionDepth_) regionDepth_--; }
void Builder::Loop() {
    Add(IR_LOOP, -1, 0);
    if (regionDepth_ + 1u >= kMaxDepth) { Fail("control flow too deep"); return; }
    region_[++regionDepth_] = ++regions_;
    loopSave_[regionDepth_] = loopFrom_;
    loopFrom_ = regionDepth_;
}
void Builder::BreakIf(Src cond, bool invert) { Add(IR_BREAK_IF, -1, 0, cond).invert = invert; }
void Builder::EndLoop() {
    Add(IR_ENDLOOP, -1, 0);
    loopFrom_ = loopSave_[regionDepth_];
    if (regionDepth_) regionDepth_--;
}
void Builder::Fetch(int dst, u8 mask, int idxGpr, int idxChan, u32 buffer) {
    Op &o = Add(IR_FETCH, dst, 0, Src{u16(idxGpr), u8(idxChan)});
    o.write = mask;
    o.src[1].sel = u16(buffer);
    Defined(dst, mask);
    if (fuse_) for (u32 c = 0; c < 4; c++) if (mask >> c & 1) value_[Reg(u32(dst), c)] = u16(n_);
}

// ------------------------------------------------------------------------------------------------ dead code
void Builder::Dce(const Export *exports, u32 numExports) {
    struct Frame { Live after, other; u32 cnt, end; bool hasElse; u32 elseAt; };
    static_assert(kMaxDepth <= 64);
    Frame fr[kMaxDepth];
    u32 d = 0, cnt = 0;
    Live live{};
    for (u32 i = 0; i < numExports; i++)
        for (int c = 0; c < 4; c++)
            if (exports[i].sel[c] < 4) live.Set(Reg(exports[i].gpr, exports[i].sel[c]));
    for (u32 i = n_; i-- > 0;) {
        Op &o = ops_[i];
        switch (o.op) {
        case IR_ENDIF:
        case IR_ENDLOOP: {
            if (d >= kMaxDepth) { Fail("control flow too deep"); return; }
            Frame &f = fr[d++];
            f.after = live; f.cnt = cnt; f.end = i; f.hasElse = false;
            cnt = 0;
            if (o.op == IR_ENDLOOP) {
                u32 depth = 0;
                for (u32 k = i; k-- > 0;) {
                    if (ops_[k].op == IR_ENDLOOP) depth++;
                    else if (ops_[k].op == IR_LOOP && depth-- == 0) break;
                    AddReads(ops_[k], live);
                }
                cnt = 1;
            }
            break;
        }
        case IR_ELSE: {
            Frame &f = fr[d - 1];
            if (cnt) { f.hasElse = true; f.other = live; f.elseAt = i; }
            else o.dead = 1;
            live = f.after;
            cnt = 0;
            break;
        }
        case IR_IF: {
            Frame &f = fr[--d];
            if (!cnt && !f.hasElse) {
                o.dead = ops_[f.end].dead = 1;
                live = f.after;
                cnt = f.cnt;
                break;
            }
            if (!cnt) { o.invert ^= 1; ops_[f.elseAt].dead = 1; live = f.other; live.Or(f.after); }
            else live.Or(f.hasElse ? f.other : f.after);
            AddReads(o, live);
            cnt = f.cnt + 1;
            break;
        }
        case IR_LOOP: cnt = fr[--d].cnt + 1; break;
        case IR_BREAK_IF: live.Or(fr[d - 1].after); AddReads(o, live); cnt++; break;
        case IR_FETCH: {
            for (int c = 0; c < 4; c++)
                if (o.write >> c & 1) {
                    if (live.Get(Reg(o.dst, c))) live.Clear(Reg(o.dst, c));
                    else o.write &= ~(1 << c);
                }
            if (!o.write) { o.dead = 1; break; }
            AddReads(o, live);
            cnt++;
            break;
        }
        default:
            if (!o.write || !live.Get(Reg(o.dst, o.dchan))) { o.dead = 1; break; }
            live.Clear(Reg(o.dst, o.dchan));
            AddReads(o, live);
            cnt++;
        }
    }
}

// ------------------------------------------------------------------------------------------------ registers
// A value keeps its channel and gets a new GPR: a live range per channel, split wherever the register's content is dead.
// What jumps over code (the other side of an IF, a loop's way back or out) covers it, so a range in program order is safe.
// Channels tied together (a fetch's result, an export's source) share a GPR. Returns the number of GPRs.
u16 Builder::NewRange(u32 reg, int last) {
    if (ranges_ >= maxRanges_) { Fail("too many values"); return 0; }
    Range &r = range_[ranges_];
    r.reg = u16(reg); r.last = last; r.first = -1; r.tie = u16(ranges_);
    return u16(ranges_++);
}
u16 Builder::Tied(u16 a) const { while (range_[a].tie != a) a = range_[a].tie; return a; }

u32 Builder::Allocate(Export *exports, u32 numExports, u32 fixedGprs) {
    struct Frame { Live after, saved, other; bool loop, hasElse; };
    Frame fr[kMaxDepth];
    u16 cur[128 * 4], end[16][4];
    Live live{}, cover{}, held{};  // held = live | cover as of the last Sync; cur = the range of a held channel
    u32 d = 0;
    ranges_ = 0;
    const auto sync = [&](int at) {
        for (u32 w = 0; w < 8; w++) {
            const uint64_t now = live.w[w] | cover.w[w];
            for (uint64_t x = now & ~held.w[w]; x; x &= x - 1) { const u32 r = w * 64 + u32(__builtin_ctzll(x)); cur[r] = NewRange(r, at); }
            for (uint64_t x = held.w[w] & ~now; x; x &= x - 1) range_[cur[w * 64 + u32(__builtin_ctzll(x))]].first = at;
            held.w[w] = now;
        }
    };
    const auto tie = [&](u16 &to, u16 r) { if (to == kNone) to = r; else range_[Tied(r)].tie = Tied(to); };
    if (numExports > 16) { Fail("too many exports"); return 0; }
    for (u32 i = 0; i < numExports; i++)
        for (int c = 0; c < 4; c++) if (exports[i].sel[c] < 4) live.Set(Reg(exports[i].gpr, exports[i].sel[c]));
    sync(int(n_));
    for (u32 i = 0; i < numExports; i++)
        for (int c = 0; c < 4; c++) end[i][c] = exports[i].sel[c] < 4 ? cur[Reg(exports[i].gpr, exports[i].sel[c])] : kNone;
    for (u32 i = 0; i < numExports; i++) {
        u16 t = kNone;
        for (u32 k = 0; k <= i; k++)  // exports of one register stay in one register
            if (exports[k].gpr == exports[i].gpr) for (int c = 0; c < 4; c++) if (end[k][c] != kNone) tie(t, end[k][c]);
    }
    for (u32 i = n_; i-- > 0 && !fail_;) {
        const Op &o = ops_[i];
        if (o.dead) continue;
        u16 *const rg = opRange_[i];
        switch (o.op) {
        case IR_ENDIF: {
            Frame &f = fr[d++];
            f.after = live; f.saved = cover; f.loop = f.hasElse = false;
            cover.Or(live);
            break;
        }
        case IR_ELSE: {
            Frame &f = fr[d - 1];
            f.hasElse = true; f.other = live;
            live = f.after;
            cover = f.saved; cover.Or(f.other);
            sync(int(i));
            break;
        }
        case IR_IF: {
            Frame &f = fr[--d];
            live.Or(f.hasElse ? f.other : f.after);
            AddReads(o, live);
            cover = f.saved;
            sync(int(i));
            rg[0] = IsGpr(o.src[0].sel) ? cur[Reg(o.src[0].sel, o.src[0].chan)] : kNone;
            break;
        }
        case IR_ENDLOOP: {
            Frame &f = fr[d++];
            f.after = live; f.saved = cover; f.loop = true;
            u32 depth = 0;
            for (u32 k = i; k-- > 0;) {
                if (ops_[k].op == IR_ENDLOOP) depth++;
                else if (ops_[k].op == IR_LOOP && depth-- == 0) break;
                if (!ops_[k].dead) AddReads(ops_[k], live);
            }
            if (!MUT(8)) cover.Or(live);
            sync(int(i));
            break;
        }
        case IR_LOOP: cover = fr[--d].saved; sync(int(i)); break;
        case IR_BREAK_IF: {
            u32 k = d;
            while (k-- > 0 && !fr[k].loop) {}
            live.Or(fr[k].after);
            AddReads(o, live);
            sync(int(i));
            rg[0] = IsGpr(o.src[0].sel) ? cur[Reg(o.src[0].sel, o.src[0].chan)] : kNone;
            break;
        }
        default: {
            const bool f = o.op == IR_FETCH;
            rg[3] = kNone;
            for (u32 c = 0; c < 4; c++) {
                if (!(f ? o.write >> c & 1 : c == o.dchan)) continue;
                const u32 r = Reg(o.dst, c);
                if (!held.Get(r)) { held.Set(r); cur[r] = NewRange(r, int(i)); }  // written, not read again (Dce is coarser in loops)
                tie(rg[3], cur[r]);
                live.Clear(r);
                if (cover.Get(r)) continue;
                range_[cur[r]].first = int(i);
                held.Clear(r);
            }
            const int n = f ? 1 : NumSrc(o.op);
            for (int k = 0; k < n; k++) {
                rg[k] = kNone;
                if (!IsGpr(o.src[k].sel)) continue;
                const u32 r = Reg(o.src[k].sel, o.src[k].chan);
                live.Set(r);
                if (!held.Get(r)) { held.Set(r); cur[r] = NewRange(r, int(i)); }
                rg[k] = cur[r];
            }
        }
        }
    }
    if (fail_) return 0;
    // a tied set starts at its earliest member; sets by start
    for (u32 k = 0; k < ranges_; k++) { range_[k].next = kNone; range_[k].gpr = 0xFF; }
    for (u32 k = 0; k < ranges_; k++) {
        const u16 t = Tied(u16(k));
        if (t == k) continue;
        if (range_[k].first < range_[t].first) range_[t].first = range_[k].first;
        range_[k].next = range_[t].next;
        range_[t].next = u16(k);
    }
    std::memset(startHead_, 0xFF, sizeof startHead_[0] * (n_ + 1));
    for (u32 k = ranges_; k-- > 0;) {
        Range &r = range_[k];
        if (r.tie != k) continue;
        r.start = startHead_[r.first + 1];
        startHead_[r.first + 1] = u16(k);
    }
    // attributes are there from the start
    int fixedFrom[4][128];
    for (auto &x : fixedFrom) for (int &f : x) f = -1;
    u32 fixedTop = 1;
    for (u32 k = 0; k < ranges_; k++) {
        const Range &r = range_[k];
        if (r.first >= 0 || r.reg / 4 >= fixedGprs || MUT(10)) continue;
        if (held.Get(r.reg) && cur[r.reg] == k) { range_[Tied(u16(k))].gpr = u8(r.reg / 4); }
    }
    for (u32 g = 1; g < fixedGprs; g++) fixedTop = g + 1;  // the fetch shader writes them all
    // the second time the same wave count's GPRs are all used, longest free first: fewer orders forced on the scheduler
    u32 top = 0, cap = kGprLimit;
    for (int pass = 0; pass < 2; pass++) {
        int from[4][128];
        std::memcpy(from, fixedFrom, sizeof from);
        u32 used = fixedTop;
        bool ok = true;
        const auto take = [&](u16 k, u32 g) {
            for (u16 m = k; m != kNone; m = range_[m].next) { int &f = from[range_[m].reg & 3][g]; const int last = MUT(9) ? range_[m].first : range_[m].last; if (last > f) f = last; }
            if (g + 1 > used) used = g + 1;
        };
        for (u32 k = 0; k < ranges_; k++) if (range_[k].tie == k && range_[k].gpr != 0xFF) take(u16(k), range_[k].gpr);
        for (u32 s = 0; s <= n_ && ok; s++)
            for (u16 k = startHead_[s]; k != kNone; k = range_[k].start) {
                Range &r = range_[k];
                if (r.gpr != 0xFF) continue;
                u32 best = 0xFF;
                int oldest = 0x7FFFFFFF;
                for (u32 g = 0; g < cap; g++) {
                    int f = -1;
                    for (u16 m = k; m != kNone; m = range_[m].next) if (from[range_[m].reg & 3][g] > f) f = from[range_[m].reg & 3][g];
                    if (f > r.first) continue;
                    if (!pass) { best = g; break; }
                    if (f < oldest) { oldest = f; best = g; }
                }
                if (best == 0xFF) { ok = false; break; }
                r.pick[pass] = u8(best);
                take(k, best);
            }
        if (!pass) {
            if (!ok) { Fail("too many GPRs"); return 0; }
            top = used;
            cap = top > kGprLimit / 2 ? top : kGprLimit / (kGprLimit / top);
            if (cap > kSpread) cap = top > kSpread ? top : kSpread;
        }
        if (pass && !ok) break;
        if (pass) top = used;
        for (u32 k = 0; k < ranges_; k++) range_[k].use = u8(pass);
    }
    const auto gprOf = [&](u16 k) { const Range &r = range_[Tied(k)]; return r.gpr != 0xFF ? r.gpr : r.pick[r.use]; };
    for (u32 i = 0; i < n_; i++) {
        Op &o = ops_[i];
        if (o.dead || o.op == IR_ELSE || o.op == IR_ENDIF || o.op == IR_LOOP || o.op == IR_ENDLOOP) continue;
        const bool mark = IsMarker(o.op);
        const int n = mark || o.op == IR_FETCH ? 1 : NumSrc(o.op);
        for (int k = 0; k < n; k++) if (IsGpr(o.src[k].sel)) o.src[k].sel = gprOf(opRange_[i][k]);
        if (!mark) o.dst = gprOf(opRange_[i][3]);
    }
    for (u32 i = 0; i < numExports; i++) {
        exports[i].gpr = 0;
        for (int c = 0; c < 4; c++) if (end[i][c] != kNone) exports[i].gpr = gprOf(end[i][c]);
    }
    return top;
}

// ------------------------------------------------------------------------------------------------ packing
bool Builder::Windows(uint64_t lines, KcLock kc[2]) {
    kc[0] = kc[1] = KcLock();
    for (int k = 0; lines; k++) {
        if (k == 2) return false;
        const u32 l = u32(__builtin_ctzll(lines));
        const bool two = (l & 15) != 15 && (lines >> (l + 1) & 1);
        kc[k].bank = u8(l >> 4); kc[k].addr = u8(l & 15); kc[k].mode = two ? 2 : 1;
        lines &= ~((two ? 3ull : 1ull) << l);
    }
    return true;
}

// finds bank swizzles for the group's instructions; g.port holds the result
bool Builder::Ports(Group &g, const u16 ops[5], u8 bank[5]) {
    struct Try {
        u8 port[3][4];
    };
    // one instruction with one swizzle into p; false if a port is taken by another GPR
    const auto put = [&](u8 p[3][4], u16 idx, int slot, int bs) {
        const Op &o = ops_[idx];
        const int n = NumSrc(o.op);
        if (slot < 4) {
            for (int k = 0; k < n; k++) {
                const Src &s = o.src[k];
                if (!IsGpr(s.sel)) continue;
                if (k == 1 && s.sel == o.src[0].sel && s.chan == o.src[0].chan) continue;
                u8 &q = p[kVecCycle[bs][k]][s.chan];
                if (q == 0xFF) q = u8(s.sel);
                else if (q != s.sel && !MUT(1)) return false;
            }
        } else {
            int cc = 0;
            for (int k = 0; k < n; k++) cc += !IsGpr(o.src[k].sel);
            if (cc > 2) return false;
            for (int k = 0; k < n; k++) {
                const Src &s = o.src[k];
                if (!IsGpr(s.sel)) continue;
                const int cyc = kSclCycle[bs][k];
                if (cyc < cc && !MUT(2)) return false;
                u8 &q = p[cyc][s.chan];
                if (q == 0xFF) q = u8(s.sel);
                else if (q != s.sel) return false;
            }
        }
        return true;
    };
    int order[5], n = 0;
    for (int s = 4; s >= 0; s--)  // trans first: fewest choices
        if (ops[s] != kNone) order[n++] = s;
    Try st[6];
    std::memset(st[0].port, 0xFF, sizeof st[0].port);
    int cur[5] = {-1, -1, -1, -1, -1}, d = 0, budget = 400;
    if (!n) return true;
    while (true) {
        const int slot = order[d], lim = slot == 4 ? 4 : 6;
        bool ok = false;
        while (++cur[d] < lim) {
            if (--budget < 0) return false;
            st[d + 1] = st[d];
            if (put(st[d + 1].port, ops[slot], slot, cur[d])) { ok = true; break; }
        }
        if (ok) {
            bank[slot] = u8(cur[d]);
            if (++d == n) { std::memcpy(g.port, st[n].port, sizeof g.port); return true; }
            cur[d] = -1;
        } else if (--d < 0) {
            return false;
        }
    }
}

u32 Builder::NewGroup(bool newClause) {
    if (ng_ >= maxGroups_ - 1) { Fail("too many groups"); return ng_ ? ng_ - 1 : 0; }
    if (newClause) {
        if (nc_ >= maxClauses_) { Fail("too many clauses"); return ng_ ? ng_ - 1 : 0; }
        Clause &c = clauses_[nc_++];
        c.first = u16(ng_); c.count = 0; c.slots = 0; c.lines = 0; c.cfop = CFA_ALU;
    }
    Group &g = groups_[ng_];
    std::memset(g.op, 0xFF, sizeof g.op);
    std::memset(g.port, 0xFF, sizeof g.port);
    g.nlit = g.ncf = 0;
    g.clause = u16(nc_ - 1);
    clauses_[nc_ - 1].count++;
    return ng_++;
}

bool Builder::TryGroup(u32 gi, Op &op, u16 idx) {
    Group &g = groups_[gi];
    Clause &cl = clauses_[g.clause];
    int cand[2], nc = 0;
    if (TransOnly(op.op)) cand[nc++] = 4;
    else {
        cand[nc++] = op.write ? op.dchan : 0;
        if (op.write) cand[nc++] = 4;
    }
    // constants: 4 literal dwords, 2 uniform (vec4, half) ports, 2 windows per clause
    u32 lit[4];
    u32 nlit = g.nlit, ncf = g.ncf;
    uint64_t lines = cl.lines;
    u16 cfile[2] = {g.cfile[0], g.cfile[1]};
    std::memcpy(lit, g.lit, sizeof lit);
    const int n = NumSrc(op.op);
    for (int k = 0; k < n; k++) {
        const Src &s = op.src[k];
        if (s.sel == SEL_LIT) {
            u32 i = 0;
            while (i < nlit && lit[i] != op.lit) i++;
            if (i == nlit) {
                if (nlit == 4) return false;
                lit[nlit++] = op.lit;
            }
        } else if (IsUni(s.sel)) {
            const u16 key = u16(s.sel << 1 | s.chan >> 1);
            u32 i = 0;
            while (i < ncf && cfile[i] != key) i++;
            if (i == ncf) {
                if (ncf == 2) return false;
                cfile[ncf++] = key;
            }
            lines |= 1ull << UniLine(s.sel);
        }
    }
    KcLock kc[2];
    if (lines != cl.lines && !Windows(lines, kc)) return false;
    const u32 slots = cl.slots + 1 + (nlit + 1) / 2 - (g.nlit + 1) / 2;
    if (slots > 127 && !MUT(3)) return false;  // one left for a predicate
    for (int c = 0; c < nc; c++) {
        if (g.op[cand[c]] != kNone) continue;
        // the hardware gives an instruction its channel's slot when that is free: trans only if it is taken
        if (c == 1 && g.op[op.dchan] == kNone && !MUT(7)) continue;
        u16 ops[5];
        u8 bank[5];
        std::memcpy(ops, g.op, sizeof ops);
        std::memcpy(bank, g.bank, sizeof bank);
        ops[cand[c]] = idx;
        if (!Ports(g, ops, bank)) continue;
        std::memcpy(g.op, ops, sizeof ops);
        std::memcpy(g.bank, bank, sizeof bank);
        std::memcpy(g.lit, lit, sizeof lit);
        std::memcpy(g.cfile, cfile, sizeof cfile);
        g.nlit = u8(nlit); g.ncf = u8(ncf);
        cl.lines = lines;
        cl.slots = u16(slots);
        return true;
    }
    return false;
}

// the level's ALU operations, in program order, each into the earliest group that takes it
void Builder::PlaceLevel(u16 head, u32 start) {
    constexpr u32 kWindow = 16;
    for (u16 i = head; i != kNone; i = ops_[i].next) {
        Op &o = ops_[i];
        u32 g = start;
        const int n = NumSrc(o.op);
        for (int k = 0; k < n; k++)
            if (IsGpr(o.src[k].sel)) {
                const u32 w = lastWrite_[Reg(o.src[k].sel, o.src[k].chan)];
                if (w > g) g = w;
            }
        if (o.write) {
            const u32 r = Reg(o.dst, o.dchan);
            if (lastWrite_[r] > g) g = lastWrite_[r];
            if (lastRead_[r] > g + 1 && !MUT(4)) g = lastRead_[r] - 1u;
            // not into the group that reads the old value as PV / PS: right on the console, but Cemu reads the register then
            if (lastRead_[r] == g + 1u && lastWrite_[r] == g && g > start) g++;
        }
        if (ng_ > g + kWindow) g = ng_ - kWindow;
        while (g < ng_ && !TryGroup(g, o, i)) g++;
        if (g >= ng_) {
            const bool first = ng_ == start;
            g = NewGroup(first);
            if (fail_) return;
            if (!TryGroup(g, o, i)) {
                // the clause is full or needs a third constant window: open another (the empty group moves there)
                if (first) { Fail("operation does not fit a group"); return; }
                ng_--;
                clauses_[nc_ - 1].count--;
                g = NewGroup(true);
                if (fail_) return;
                if (!TryGroup(g, o, i)) { Fail("operation does not fit a group"); return; }
            }
        }
        for (int k = 0; k < n; k++)
            if (IsGpr(o.src[k].sel)) {
                u16 &r = lastRead_[Reg(o.src[k].sel, o.src[k].chan)];
                if (g + 1 > r) r = u16(g + 1);
            }
        if (o.write) lastWrite_[Reg(o.dst, o.dchan)] = u16(g + 1);
    }
}

// A block's operations in levels: ALU(0) fetches(0) ALU(1) fetches(1) ...; lists in levelHead_[2 * level + fetch], program order.
u32 Builder::Levels(u32 begin, u32 end) {
    if (++stamp_ == 0) { std::memset(lvStamp_, 0, sizeof lvStamp_); stamp_ = 1; }
    const auto touch = [&](u32 r) {
        if (lvStamp_[r] != stamp_) { lvStamp_[r] = stamp_; lvRead_[r] = lvWriteA_[r] = lvWriteF_[r] = 0; }
    };
    const auto up = [](u16 &v, u32 l) { if (l > v) v = u16(l); };
    u32 levels = 0;
    for (u32 i = begin; i < end; i++) {
        Op &o = ops_[i];
        if (o.dead) continue;
        const bool f = o.op == IR_FETCH;
        u32 l = 0;
        const int n = f ? 1 : NumSrc(o.op);
        for (int k = 0; k < n; k++)
            if (IsGpr(o.src[k].sel)) {
                const u32 r = Reg(o.src[k].sel, o.src[k].chan);
                touch(r);
                if (lvRead_[r] > l) l = lvRead_[r];
            }
        for (int c = 0; c < 4; c++) {
            if (!(f || (o.write && c == o.dchan))) continue;  // a fetch counts for its whole register
            const u32 r = Reg(o.dst, c);
            touch(r);
            const u32 w = f ? lvWriteF_[r] : lvWriteA_[r];
            if (w > l) l = w;
        }
        for (int k = 0; k < n; k++)
            if (IsGpr(o.src[k].sel)) {
                const u32 r = Reg(o.src[k].sel, o.src[k].chan);
                up(lvWriteA_[r], f && !MUT(5) ? l + 1 : l);
                up(lvWriteF_[r], f ? l + 1 : l);
            }
        for (int c = 0; c < 4; c++) {
            if (!(f || (o.write && c == o.dchan))) continue;  // a fetch counts for its whole register
            const u32 r = Reg(o.dst, c), v = f ? l + 1 : l;
            up(lvRead_[r], v); up(lvWriteA_[r], v); up(lvWriteF_[r], v);
        }
        o.level = u16(l);
        while (levels <= l) {
            if (2 * levels + 1 >= maxOps_) { Fail("too many fetch levels"); return 0; }
            levelHead_[2 * levels] = levelHead_[2 * levels + 1] = kNone;
            levels++;
        }
        const u32 q = 2 * l + f;
        o.next = kNone;
        if (levelHead_[q] == kNone) levelHead_[q] = u16(i);
        else ops_[levelTail_[q]].next = u16(i);
        levelTail_[q] = u16(i);
    }
    return levels;
}

// Every block in level order, dead operations left out. Done before the registers are given out: then a reused register never
// separates fetches (or ALU work) that could share a clause.
void Builder::LevelOrder() {
    u32 n = 0;
    for (u32 b = 0; b < n_;) {
        u32 e = b;
        while (e < n_ && (!IsMarker(ops_[e].op) || ops_[e].dead)) e++;
        const u32 levels = Levels(b, e);
        if (fail_) return;
        for (u32 q = 0; q < 2 * levels; q++)
            for (u16 i = levelHead_[q]; i != kNone; i = ops_[i].next) sorted_[n++] = ops_[i];
        if (e < n_) sorted_[n++] = ops_[e];
        b = e + 1;
    }
    std::memcpy(static_cast<void *>(ops_), sorted_, n * sizeof(Op));
    n_ = n;
}

// one straight-line run of operations [begin, end); end is a marker or the program's end. An IF / BREAK_IF marker's
// predicate goes into a group of its own, the last of its clause (an exec-mask predicate with ALU groups after it in
// the same clause draws nothing on the console).
void Builder::ScheduleBlock(u32 begin, u32 end) {
    const bool pred = end < n_ && (ops_[end].op == IR_IF || ops_[end].op == IR_BREAK_IF);
    const u32 levels = Levels(begin, end);
    const u32 lastLevel = levels ? levels - 1 : 0;
    for (u32 l = 0; l < levels || (pred && l == 0); l++) {
        const u32 firstClause = nc_, start = ng_;
        if (l < levels) PlaceLevel(levelHead_[2 * l], start);
        if (fail_) return;
        // the last level's fetches feed nothing in this block except the next blocks: emit them, then the predicate
        const bool fetches = l < levels && levelHead_[2 * l + 1] != kNone;
        const auto addPred = [&]() {
            Op &m = ops_[end];
            const u32 idx = end;
            const bool open = nc_ > firstClause && !fetches;
            const u32 g = NewGroup(!open);
            if (fail_) return;
            const bool inv = m.invert;
            Op &o = ops_[idx];
            o.op = inv ? PRED_SETE_INT : PRED_SETNE_INT;
            o.src[1] = Src{SEL_0, 0};
            o.write = 0;
            groups_[g].op[0] = u16(idx);
            groups_[g].bank[0] = 0;
            clauses_[nc_ - 1].slots++;
            clauses_[nc_ - 1].cfop = CFA_PUSH_BEFORE;
        };
        const bool last = l >= lastLevel;
        if (pred && last && !fetches) addPred();
        if (fail_) return;
        EmitClauses(firstClause);
        if (fetches) {
            u32 cnt = 0;
            u16 i = levelHead_[2 * l + 1];
            while (i != kNone) {
                while (nb_ & 3) body_[nb_++] = 0;
                const u32 at = nb_ / 2;
                for (cnt = 0; i != kNone && cnt < 8; cnt++, i = ops_[i].next) {
                    const Op &o = ops_[i];
                    if (nb_ + 4 > sizeof body_ / 4) { Fail("program too big"); return; }
                    u32 *w = body_ + nb_;
                    EncodeUniformFetch(o.src[1].sel, o.src[0].sel, o.src[0].chan, o.dst, w);
                    for (int c = 0; c < 4; c++)
                        if (!(o.write >> c & 1)) w[1] |= 7u << (9 + 3 * c);
                    nb_ += 4;
                    st_.fetches++;
                }
                u32 w0, w1;
                EncodeCf(CF_TEX, at, 0, cnt - 1, 0, 0, 1, w0, w1);
                cf_[AddCf(w0, w1)].kind = 2;
                st_.fetchClauses++;
            }
            if (pred && last) {
                const u32 fc = nc_;
                addPred();
                if (fail_) return;
                EmitClauses(fc);
            }
        }
    }
}

// ------------------------------------------------------------------------------------------------ words
u32 Builder::AddCf(u32 w0, u32 w1) {
    if (ncf_ >= maxCf_) { Fail("too many CF words"); return ncf_ - 1; }
    cf_[ncf_] = {w0, w1, 0};
    labelAtEnd_ = false;
    return ncf_++;
}

void Builder::EmitClauses(u32 first) {
    for (u32 ci = first; ci < nc_; ci++) {
        const Clause &c = clauses_[ci];
        KcLock kc[2];
        Windows(c.lines, kc);
        const u32 at = nb_ / 2;
        const Group *prev = nullptr;
        for (u32 gi = c.first; gi < u32(c.first) + c.count; gi++) {
            const Group &g = groups_[gi];
            int lastSlot = 4;
            while (lastSlot > 0 && g.op[lastSlot] == kNone) lastSlot--;
            if (nb_ + 14 > maxBody_) { Fail("program too big"); return; }
            for (int s = 0; s <= lastSlot; s++) {
                if (g.op[s] == kNone) continue;
                const Op &o = ops_[g.op[s]];
                Alu a;
                a.op = o.op; a.dst = o.write ? o.dst : 0; a.dchan = s < 4 ? u8(s) : o.dchan; a.write = o.write; a.clamp = o.clamp;
                a.bank = g.bank[s]; a.last = s == lastSlot;
                if (o.op >= PRED_SETE && o.op <= PRED_SETNE_INT && !o.write && (o.op == PRED_SETE_INT || o.op == PRED_SETNE_INT)) a.execMask = 1;
                const int n = NumSrc(o.op);
                for (int k = 0; k < n; k++) {
                    Src r = o.src[k];
                    if (r.sel == SEL_LIT) {
                        u8 i = 0;
                        while (g.lit[i] != o.lit) i++;
                        r.chan = i;
                    } else if (IsUni(r.sel)) {
                        const u32 bank = r.sel >> 8 & 3, v = r.sel & 0xFF;
                        const int w = kc[0].mode && kc[0].bank == bank && v / 16 >= kc[0].addr && v / 16 < u32(kc[0].addr + kc[0].mode) ? 0 : 1;
                        r.sel = u16((w ? SEL_KC1 : SEL_KC0) + v - 16 * kc[w].addr);
                    } else if (IsGpr(r.sel) && prev) {
                        for (int p = 0; p < 5; p++) {
                            if (prev->op[p] == kNone) continue;
                            const Op &po = ops_[prev->op[p]];
                            if (!po.write || po.dst != r.sel || po.dchan != r.chan) continue;
                            r.sel = p < 4 && !MUT(6) ? SEL_PV : SEL_PS;
                            r.chan = p < 4 ? u8(p) : 0;
                            st_.pvReads++;
                            break;
                        }
                    }
                    a.src[k] = r;
                }
                Encode(a, body_[nb_], body_[nb_ + 1]);
                nb_ += 2;
                st_.ops++;
            }
            for (u32 l = 0; l < g.nlit; l++) body_[nb_++] = g.lit[l];
            if (nb_ & 1) body_[nb_++] = 0;
            st_.literals += g.nlit;
            st_.groups++;
            prev = &g;
        }
        u32 w0, w1;
        EncodeCfAlu(c.cfop, at, nb_ / 2 - at, kc, 1, w0, w1);
        cf_[AddCf(w0, w1)].kind = 1;
        st_.aluClauses++;
    }
}

// stack entries, the rule read from CafeGLSL's output: 8 elements per loop, ended ones included (what the hardware needs is
// less, but not known), 1 per IF, 2 more once an IF is inside; 4 elements an entry, never 0
void Builder::Push(bool loop) {
    if (loop) loop_++; else push_++;
    const u32 e = loop_ * (MUT(11) ? 4 : 8) + push_ + (push_ ? 2 : 0), s = (e + 3) / 4;
    if (s > maxStack_) maxStack_ = s;
}
void Builder::Pop(bool loop) { if (!loop) push_--; }

void Builder::PopStack() {
    // the pop joins the last ALU clause unless a jump lands right after it
    if (ncf_ && !labelAtEnd_ && cf_[ncf_ - 1].kind == 1 && (cf_[ncf_ - 1].w1 >> 26 & 15) == CFA_ALU) {
        cf_[ncf_ - 1].w1 = (cf_[ncf_ - 1].w1 & ~(15u << 26)) | u32(CFA_POP_AFTER) << 26;
    } else {
        u32 w0, w1;
        EncodeCf(CF_POP, ncf_ + 1, 1, 0, 0, 0, 1, w0, w1);
        AddCf(w0, w1);
    }
    Pop(false);
}

const char *Builder::Assemble(const Export *wanted, u32 numExports, u32 fixedGprs, Program &out) {
    if (fail_) return fail_;
    if (numExports > 16) return "too many exports";
    Export exports[16];
    for (u32 i = 0; i < numExports; i++) exports[i] = wanted[i];
    Fuse(exports, numExports);
    Dce(exports, numExports);
    if (fail_) return fail_;
    LevelOrder();
    if (fail_) return fail_;
    const u32 numGprs = Allocate(exports, numExports, fixedGprs);
    if (fail_) return fail_;
    u32 w0, w1;
    EncodeCf(CF_CALL_FS, 0, 0, 0, 0, 0, 1, w0, w1);
    AddCf(w0, w1);
    struct Ctl { u32 cf, mid; } ctl[kMaxDepth];
    u32 d = 0;
    const auto setPop = [&](u32 cf, u32 pop) { cf_[cf].w1 = (cf_[cf].w1 & ~7u) | pop; };
    for (u32 i = 0; i < n_ && !fail_;) {
        u32 e = i;
        while (e < n_ && !(IsMarker(ops_[e].op) && !ops_[e].dead)) e++;
        const u16 m = e < n_ ? ops_[e].op : u16(NOP);

        ScheduleBlock(i, e);
        if (fail_) break;
        i = e + 1;
        if (e >= n_) break;
        switch (m) {
        case IR_IF:
            if (d >= kMaxDepth) { Fail("control flow too deep"); break; }
            Push(false);
            EncodeCf(CF_JUMP, 0, 0, 0, 0, 0, 1, w0, w1);
            ctl[d].cf = AddCf(w0, w1);
            ctl[d++].mid = 0;
            break;
        case IR_ELSE:
            EncodeCf(CF_ELSE, 0, 1, 0, 0, 0, 1, w0, w1);
            ctl[d - 1].mid = AddCf(w0, w1);
            cf_[ctl[d - 1].cf].w0 = ctl[d - 1].mid;
            break;
        case IR_ENDIF: {
            d--;
            PopStack();
            if (ctl[d].mid) cf_[ctl[d].mid].w0 = ncf_;
            else { cf_[ctl[d].cf].w0 = ncf_; setPop(ctl[d].cf, 1); }
            labelAtEnd_ = true;
            break;
        }
        case IR_LOOP:
            if (d >= kMaxDepth) { Fail("control flow too deep"); break; }
            Push(true);
            EncodeCf(CF_LOOP_START_DX10, 0, 0, 0, 0, 0, 1, w0, w1);
            ctl[d].cf = AddCf(w0, w1);
            ctl[d++].mid = 0;
            break;
        case IR_BREAK_IF:  // IF cond: BREAK
            Push(false);
            EncodeCf(CF_JUMP, ncf_ + 3, 1, 0, 0, 0, 1, w0, w1);
            AddCf(w0, w1);
            EncodeCf(CF_LOOP_BREAK, 0, 0, 0, 0, 0, 1, w0, w1);
            if (ctl[d - 1].mid) { Fail("two breaks in a loop"); break; }
            ctl[d - 1].mid = AddCf(w0, w1);
            PopStack();
            labelAtEnd_ = true;
            break;
        case IR_ENDLOOP:
            d--;
            EncodeCf(CF_LOOP_END, ctl[d].cf + 1, 0, 0, 0, 0, 1, w0, w1);
            cf_[ctl[d].mid].w0 = AddCf(w0, w1);
            cf_[ctl[d].cf].w0 = ncf_;
            labelAtEnd_ = true;
            Pop(true);
            break;
        }
    }
    if (fail_) return fail_;
    for (u32 i = 0; i < numExports; i++) {
        bool done = true;
        for (u32 k = i + 1; k < numExports; k++) done &= exports[k].type != exports[i].type;
        EncodeExport(done ? CF_EXPORT_DONE : CF_EXPORT, exports[i].type, exports[i].base, exports[i].gpr, exports[i].sel, 1, i + 1 == numExports, 1, w0, w1);
        AddCf(w0, w1);
    }
    if (fail_) return fail_;
    // CF words, then the clause bodies (fetch clauses on 16 bytes)
    const u32 base = (ncf_ + 1) & ~1u, dwords = base * 2 + nb_, size = (dwords * 4 + 255) & ~255u;
    if (size > out.cap) return "program buffer too small";
    for (u32 i = 0; i < ncf_; i++) {
        Put(out.code + 8 * i, cf_[i].w0 + (cf_[i].kind ? base : 0));
        Put(out.code + 8 * i + 4, cf_[i].w1);
    }
    for (u32 p = ncf_ * 8; p < base * 8; p++) out.code[p] = 0;
    for (u32 i = 0; i < nb_; i++) Put(out.code + base * 8 + 4 * i, body_[i]);
    std::memset(out.code + dwords * 4, 0, size - dwords * 4);
    st_.cf = ncf_;
    out.size = size;
    out.gprs = numGprs;
    out.stack = maxStack_;
    out.stats = st_;
    return nullptr;
}

}  // namespace r700
