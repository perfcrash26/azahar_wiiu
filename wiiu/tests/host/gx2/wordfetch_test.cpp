// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 unit test of vertex/word_fetch.h (vtxwordfetch):
//  1. plan: the NSMB2 layouts (st40 ... u2@38, st24 ... u2@22) and the edge cases (byte runs
//     crossing a word, 3 bytes, signed, normalised, 16-bit, unaligned stride or base, s16swap,
//     vtxalign off): which streams are word-fetched (offset, format, selects) and which loaders
//     still repack; word fetch off == the old PlanRepack rule (copied below as the reference).
//  2. fetch: random PICA layouts (byte / short / float attributes, 1-4 elements, padding,
//     intattr and fetch8888 on or off) and random vertex bytes through (a) the old repack + fetch
//     and (b) word fetch + selects: every shader input equal, every fetch 4-byte aligned, no read
//     past the vertex. Planted mutants of the rule must each be caught.
//   Built and run by wiiu/tests/host (wiiu_host_tests, ctest).
// Result line: result wordfetch layouts=N word=W fetches=F bad=B mutants_caught=C/M

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>
#include "video_core/renderer_gx2/vertex/word_fetch.h"

using namespace GX2::WordFetch;
using u32 = std::uint32_t;
using u8 = std::uint8_t;

namespace {

// vertex/attrib_format.h (it includes gx2/enum.h, so the values are copied here)
constexpr u32 TypeOf16[] = {0, 0x02, 0x07, 0x0E, 0x0E};
constexpr u32 TypeOfF[] = {0, 0x06, 0x0D, 0x11, 0x13};
constexpr u32 AttribMasks[] = {0, 0x00040405, 0x00010405, 0x00010205, 0x00010203};
constexpr u32 AttribMasksInt[] = {0, 0x00040404, 0x00010404, 0x00010204, 0x00010203};
enum Pica : u32 { BYTE, UBYTE, SHORT, FLOAT };

u32 GxFormat(u32 pica, u32 elements, bool as_int, bool f8888) {
    if (pica == FLOAT)
        return FlagScaled | TypeOfF[elements];
    const bool byte = pica != SHORT;
    const u32 type = byte ? (elements == 1 ? Type8 : elements == 2 && !f8888 ? Type8_8 : Type8_8_8_8)
                          : TypeOf16[elements];
    if (as_int)
        return FlagInteger | type | (pica != UBYTE ? FlagSigned : 0);
    return FlagScaled | type | (pica != UBYTE ? FlagSigned : 0);
}

// The old PlanRepack rule (vertex/arrays.cpp before vtxwordfetch; diag/vc_rules.h RepackMask)
bool OldRepack(u32 stride, bool base_unaligned, const Stream* s, u32 n, bool align, bool swap) {
    bool r = false;
    if (align) {
        r = (stride & 3) != 0 || base_unaligned;
        for (u32 i = 0; i < n; i++)
            r |= (s[i].offset & 3) != 0;
    }
    if (swap)
        for (u32 i = 0; i < n; i++)
            r |= s[i].swapped;
    return r;
}

// ---- a Latte vertex fetch, as far as these formats go ----
struct Comp {
    int kind; // 0 int, 1 float (scaled / normalised / float), 2 constant, -1 missing
    double v;
    bool operator==(const Comp& o) const { return kind == o.kind && v == o.v; }
};
struct Input {
    Comp c[4];
    bool operator==(const Input& o) const {
        for (int i = 0; i < 4; i++)
            if (!(c[i] == o.c[i]))
                return false;
        return true;
    }
};

struct Fetcher {
    u32 illegal = 0; // unaligned fetches
    u32 past = 0;    // bytes read past the vertex (slack allowed only for masked components)

    Input Fetch(const u8* vtx, u32 stride, u32 format, u32 offset, u32 mask) {
        if ((offset & 3) || (stride & 3)) // every vertex's fetch must be aligned
            illegal++;
        const u32 t = format & TypeMask;
        u32 ncomp = 0, esize = 0;
        bool flt = false;
        switch (t) {
        case 0x00: ncomp = 1, esize = 1; break;
        case 0x04: ncomp = 2, esize = 1; break;
        case 0x0A: ncomp = 4, esize = 1; break;
        case 0x02: ncomp = 1, esize = 2; break;
        case 0x07: ncomp = 2, esize = 2; break;
        case 0x0E: ncomp = 4, esize = 2; break;
        case 0x06: ncomp = 1, esize = 4, flt = true; break;
        case 0x0D: ncomp = 2, esize = 4, flt = true; break;
        case 0x11: ncomp = 3, esize = 4, flt = true; break;
        case 0x13: ncomp = 4, esize = 4, flt = true; break;
        default: illegal++; break;
        }
        Comp raw[4];
        for (u32 c = 0; c < 4; c++) {
            if (c >= ncomp) {
                raw[c] = {-1, 0};
                continue;
            }
            const u8* p = vtx + offset + c * esize;
            if (flt) {
                u32 bits = p[0] | p[1] << 8 | p[2] << 16 | static_cast<u32>(p[3]) << 24;
                raw[c] = {1, static_cast<double>(bits)}; // raw bits: same format on both sides
            } else {
                const bool sgn = format & FlagSigned;
                double v;
                if (esize == 1)
                    v = sgn ? static_cast<std::int8_t>(p[0]) : p[0];
                else
                    v = sgn ? static_cast<std::int16_t>(p[0] | p[1] << 8) : (p[0] | p[1] << 8);
                if (format & FlagInteger)
                    raw[c] = {0, v};
                else if (format & FlagScaled)
                    raw[c] = {1, v};
                else { // normalised
                    const double m = esize == 1 ? (sgn ? 127.0 : 255.0) : (sgn ? 32767.0 : 65535.0);
                    raw[c] = {1, std::max(v / m, -1.0)};
                }
            }
        }
        Input in;
        for (u32 lane = 0; lane < 4; lane++) {
            const u32 sel = (mask >> (24 - 8 * lane)) & 0xFF;
            if (sel < 4) {
                in.c[lane] = raw[sel];
                if (raw[sel].kind < 0)
                    illegal++; // a missing component selected
                else if (offset + (sel + 1) * esize > stride)
                    past++;
            } else {
                in.c[lane] = {2, sel == SelOne ? 1.0 : sel == SelZero ? 0.0 : -7.0};
            }
        }
        return in;
    }
};

struct Layout {
    u32 stride;
    u32 n;
    Stream s[12];
    u32 mask[12];
};

// A random PICA loader (AddLoaderStreams' offsets: elements aligned to their size, padding
// components aligned to 4), mostly with a 4-aligned stride
Layout RandomLayout(std::mt19937& rng, bool as_int, bool f8888, bool swap_on) {
    Layout l{};
    u32 offset = 0;
    const u32 comps = 1 + rng() % 8;
    for (u32 c = 0; c < comps && l.n < 12; c++) {
        if (rng() % 8 == 0) { // padding
            offset = (offset + 3) & ~3u;
            offset += 4 * (1 + rng() % 4);
            continue;
        }
        const u32 r = rng() % 10;
        const u32 pica = r < 5 ? (rng() & 1 ? UBYTE : BYTE) : r < 7 ? SHORT : FLOAT;
        const u32 elements = 1 + rng() % 4;
        const u32 esize = pica == FLOAT ? 4 : pica == SHORT ? 2 : 1;
        offset = (offset + esize - 1) & ~(esize - 1);
        Stream& s = l.s[l.n];
        s.format = GxFormat(pica, elements, as_int, f8888);
        // normalised (no flags) too: not what AttribFormat makes today, but the rule must hold
        if (pica != FLOAT && !as_int && rng() % 4 == 0)
            s.format &= ~FlagScaled;
        s.bytes = elements * esize;
        s.offset = offset;
        s.swapped = swap_on && as_int && elements >= 2 && pica == SHORT;
        l.mask[l.n] = as_int && pica != FLOAT ? AttribMasksInt[elements] : AttribMasks[elements];
        l.n++;
        offset += elements * esize;
    }
    const u32 end = offset ? offset : 4;
    l.stride = rng() % 6 == 0 ? end + rng() % 4 : (end + 3) & ~3u;
    if (l.stride < end)
        l.stride = end;
    return l;
}

enum Mutant : u32 {
    MNone,
    MFirstPlus1,   // selects start one component late
    MNoOffsetDown, // fetch at the unaligned offset
    MDropSigned,   // wide format loses the signed flag
    MDropInteger,  // wide format loses the integer flag
    MOneLane,      // only the first lane re-selected
    MCrossWord,    // byte runs crossing a word allowed
    MShorts,       // 16-bit streams treated as bytes
    MIgnoreStride, // unaligned stride not repacked
    MCount
};

// The plan as arrays.cpp applies it, with a planted bug
Plan PlanM(const Layout& l, bool base_unaligned, bool align, bool swap, Mutant m) {
    if (m == MCrossWord || m == MShorts || m == MIgnoreStride) {
        Plan p;
        if (align) {
            p.repack = (m != MIgnoreStride && (l.stride & 3) != 0) || base_unaligned;
            for (u32 i = 0; i < l.n; i++) {
                if ((l.s[i].offset & 3) == 0)
                    continue;
                const bool byte = IsByteFormat(l.s[i].format) ||
                                  (m == MShorts && (l.s[i].format & TypeMask) == 0x02);
                const u32 b = l.s[i].offset & 3;
                const bool fits = m == MCrossWord ? b + l.s[i].bytes <= 7 : b + l.s[i].bytes <= 4;
                if (byte && fits)
                    p.word |= 1u << i;
                else
                    p.repack = true;
            }
        }
        if (swap)
            for (u32 i = 0; i < l.n; i++)
                p.repack |= l.s[i].swapped;
        if (p.repack)
            p.word = 0;
        return p;
    }
    return PlanLoader(l.stride, base_unaligned, l.s, l.n, align, swap, true);
}

// (a) the old path: the repacked copy (each stream at its 4-aligned slot, zero padding) or the
// array as it is, fetched with the stream's own format and selects. (s16swap: the copy swaps the
// bytes and the fetch's 8_IN_16 swaps them back, so the copy here keeps them as they are.)
void FetchOld(Fetcher& f, const Layout& l, const u8* vtx, bool repack, Input* out) {
    if (!repack) {
        for (u32 i = 0; i < l.n; i++)
            out[i] = f.Fetch(vtx, l.stride, l.s[i].format, l.s[i].offset, l.mask[i]);
        return;
    }
    u8 packed[12 * 16 + 16]{};
    u32 at[12], p = 0;
    for (u32 i = 0; i < l.n; i++) {
        at[i] = p;
        std::memcpy(packed + p, vtx + l.s[i].offset, l.s[i].bytes);
        p += (l.s[i].bytes + 3) & ~3u;
    }
    const u32 stride = p < 4 ? 4 : p;
    for (u32 i = 0; i < l.n; i++)
        out[i] = f.Fetch(packed, stride, l.s[i].format, at[i], l.mask[i]);
}

// (b) the new path: the plan's repack as (a), else the array as it is with the word-fetched
// streams moved to their word, widened, and their selects moved (MNone: word_fetch.h as
// arrays.cpp applies it; the mutants plant one bug each)
void FetchNew(Fetcher& f, const Layout& l, const u8* vtx, const Plan& plan, Mutant m, Input* out) {
    if (plan.repack) {
        FetchOld(f, l, vtx, true, out);
        return;
    }
    for (u32 i = 0; i < l.n; i++) {
        const Stream& s = l.s[i];
        u32 fmt = s.format, off = s.offset, mask = l.mask[i];
        if (plan.word & (1u << i)) {
            const auto sel = For(s.format, s.bytes, s.offset);
            if (m == MNone && !sel.ok)
                f.illegal++; // the plan word-fetches a stream For refuses
            const u32 b = s.offset & 3;
            u32 first = sel.ok ? sel.first : b;
            off = sel.ok ? sel.offset : s.offset - b;
            fmt = WideFormat(s.format);
            if (m == MFirstPlus1)
                first = (first + 1) & 3;
            if (m == MNoOffsetDown)
                off = s.offset;
            if (m == MDropSigned)
                fmt &= ~FlagSigned;
            if (m == MDropInteger)
                fmt &= ~FlagInteger;
            mask = Mask(l.mask[i], m == MOneLane ? 1 : s.bytes, first);
            // MNone: arrays.cpp's step (Rewrite) gives the same fields
            if (m == MNone && sel.ok) {
                const GX2::WordFetch::Fetch w = Rewrite(s, l.mask[i]);
                if (w.offset != off || w.format != fmt || w.mask != mask)
                    f.illegal++;
            }
        }
        out[i] = f.Fetch(vtx, l.stride, fmt, off, mask);
    }
}

struct Stats {
    std::uint64_t layouts = 0, word = 0, fetches = 0, bad = 0;
};

// Returns the mismatches (bad inputs, illegal fetches, reads past the vertex) over random layouts
Stats Run(std::uint32_t seed, int count, Mutant m) {
    std::mt19937 rng(seed);
    Stats st;
    for (int t = 0; t < count; t++) {
        const bool as_int = rng() % 4 != 0, f8888 = rng() % 4 == 0, swap = rng() % 8 == 0;
        const bool align = rng() % 16 != 0, base_unaligned = rng() % 16 == 0;
        Layout l = RandomLayout(rng, as_int, f8888, swap);
        if (l.stride > 240)
            continue;
        const Plan plan = PlanM(l, base_unaligned, align, swap, m);
        const bool old = OldRepack(l.stride, base_unaligned, l.s, l.n, align, swap);
        st.layouts++;
        st.word += plan.word != 0;
        if (m == MNone) {
            // word fetch never adds a repack, only removes one; no word fetch where none repacked
            if (plan.repack && !old)
                st.bad++;
            if (plan.word && !old)
                st.bad++;
            const Plan off = PlanLoader(l.stride, base_unaligned, l.s, l.n, align, swap, false);
            if (off.repack != old || off.word != 0)
                st.bad++;
        }
        if (!align && !plan.repack)
            continue; // vtxalign=0: unaligned fetches by design (the old behaviour)
        for (int v = 0; v < 8; v++) {
            u8 vtx[256 + 16];
            for (auto& b : vtx)
                b = static_cast<u8>(rng());
            if (v == 0)
                std::memset(vtx, 0x80, sizeof(vtx)); // sign edges
            if (v == 1)
                std::memset(vtx, 0x7F, sizeof(vtx));
            Fetcher fa, fb;
            Input a[12], b[12];
            FetchOld(fa, l, vtx, old, a);
            FetchNew(fb, l, vtx, plan, m, b);
            for (u32 i = 0; i < l.n; i++) {
                st.fetches++;
                if (!(a[i] == b[i]))
                    st.bad++;
            }
            // the old path is legal when it repacked; the new one must always be
            if (fb.illegal || fb.past)
                st.bad++;
        }
    }
    return st;
}

// A hand-written layout; elements (for the selects) from the format type and size
Layout Make(u32 stride, std::initializer_list<Stream> s, bool as_int) {
    Layout l{};
    l.stride = stride;
    for (const auto& x : s) {
        l.s[l.n] = x;
        const u32 t = x.format & TypeMask;
        const bool flt = t == 0x06 || t == 0x0D || t == 0x11 || t == 0x13;
        const u32 el = IsByteFormat(x.format) ? x.bytes : flt ? x.bytes / 4 : x.bytes / 2;
        l.mask[l.n] = as_int && !flt ? AttribMasksInt[el] : AttribMasks[el];
        l.n++;
    }
    return l;
}

} // namespace

TEST_CASE("gx2 word fetch: NSMB2 layouts and edge cases", "[gx2][wordfetch]") {
    const u32 f3 = FlagScaled | 0x11, f2 = FlagScaled | 0x0D;
    const u32 u4 = FlagInteger | Type8_8_8_8, u2 = FlagInteger | Type8_8;
    // st40 f3@0 f3@12 f2@24 u4@32 u2@36 u2@38 (vcdata 12-22: 100 % of NSMB2's repacked bytes)
    const Layout ns = Make(40, {{f3, 12, 0, false}, {f3, 12, 12, false}, {f2, 8, 24, false},
                                {u4, 4, 32, false}, {u2, 2, 36, false}, {u2, 2, 38, false}}, true);
    const Plan p = PlanLoader(ns.stride, false, ns.s, ns.n, true, false, true);
    CHECK(!p.repack);
    CHECK(p.word == (1u << 5));
    const auto sel = For(u2, 2, 38);
    CHECK(sel.ok);
    CHECK(sel.offset == 36);
    CHECK(sel.first == 2);
    CHECK(WideFormat(u2) == (FlagInteger | Type8_8_8_8));
    CHECK(Mask(AttribMasksInt[2], 2, 2) == 0x02030404u); // x = z, y = w, z = 0, w = 0 (shader w = 1)
    CHECK(Mask(AttribMasks[2], 2, 2) == 0x02030405u);
    // the stream as arrays.cpp rewrites it (Rewrite)
    const GX2::WordFetch::Fetch w = Rewrite(ns.s[5], ns.mask[5]);
    CHECK(w.offset == 36);
    CHECK(w.format == (FlagInteger | Type8_8_8_8));
    CHECK(w.mask == 0x02030404u);
    // vtxwordfetch=0: today's plan (repack)
    const Plan p0 = PlanLoader(ns.stride, false, ns.s, ns.n, true, false, false);
    CHECK(p0.repack);
    CHECK(p0.word == 0);
    // with the base unaligned (vtxinplace) or s16swap streams it still repacks whole
    CHECK(PlanLoader(ns.stride, true, ns.s, ns.n, true, false, true).repack);
    CHECK(PlanLoader(ns.stride, true, ns.s, ns.n, true, false, true).word == 0);
    // vtxalign=0: nothing changes (no repack, no word fetch)
    const Plan pa = PlanLoader(ns.stride, false, ns.s, ns.n, false, false, true);
    CHECK((!pa.repack && pa.word == 0));
    // st24 f3@0 f2@12 u2@20 u2@22 (frames 1001-1705)
    const Layout ns2 = Make(24, {{f3, 12, 0, false}, {f2, 8, 12, false}, {u2, 2, 20, false},
                                 {u2, 2, 22, false}}, true);
    const Plan q = PlanLoader(ns2.stride, false, ns2.s, ns2.n, true, false, true);
    CHECK((!q.repack && q.word == (1u << 3)));
    // a stride not a multiple of 4 still repacks
    const Layout odd = Make(42, {{f3, 12, 0, false}, {u2, 2, 38, false}}, true);
    CHECK(PlanLoader(odd.stride, false, odd.s, odd.n, true, false, true).repack);
    // byte runs: crossing a word repacks; 3 bytes at 1 mod 4 and 1 byte at 3 mod 4 do not
    CHECK(!For(u2, 2, 39).ok);
    CHECK(!For(FlagInteger | Type8_8_8_8, 3, 38).ok);
    CHECK(For(FlagInteger | Type8_8_8_8, 3, 37).first == 1);
    CHECK(For(FlagInteger | Type8, 1, 39).first == 3); // Pokemon OR's bone weights at 39 / 51
    CHECK(For(FlagInteger | Type8, 1, 51).offset == 48);
    CHECK(!For(FlagInteger | Type8_8_8_8, 4, 37).ok); // 4 bytes unaligned always cross
    CHECK(!For(u2, 2, 36).ok);                        // aligned: nothing to do
    const Layout cross = Make(40, {{f3, 12, 0, false}, {u2, 2, 39, false}}, true);
    CHECK(PlanLoader(cross.stride, false, cross.s, cross.n, true, false, true).repack);
    // signed / scaled / normalised keep their flags
    CHECK(WideFormat(FlagSigned | FlagInteger | Type8_8) == (FlagSigned | FlagInteger | Type8_8_8_8));
    CHECK(WideFormat(FlagSigned | FlagScaled | Type8) == (FlagSigned | FlagScaled | Type8_8_8_8));
    CHECK(WideFormat(FlagSigned | Type8_8) == (FlagSigned | Type8_8_8_8));
    CHECK(Mask(AttribMasks[1], 1, 3) == 0x03040405u);
    CHECK(Mask(AttribMasks[3], 3, 1) == 0x01020305u);
    // 16-bit attributes are never word-fetched (s16 at 2 mod 4: repack as before)
    const u32 s1 = FlagSigned | FlagInteger | 0x02;
    CHECK(!For(s1, 2, 38).ok);
    const Layout sh = Make(40, {{f3, 12, 0, false}, {s1, 2, 38, false}}, true);
    CHECK(PlanLoader(sh.stride, false, sh.s, sh.n, true, false, true).repack);
    // s16swap: a swapped stream repacks the loader, word fetch or not
    const Layout sw = Make(40, {{FlagSigned | FlagInteger | 0x07, 4, 0, true}, {u2, 2, 38, false}}, true);
    const Plan ps = PlanLoader(sw.stride, false, sw.s, sw.n, true, true, true);
    CHECK((ps.repack && ps.word == 0));
}

TEST_CASE("gx2 word fetch: fetched values equal the repacked fetch, mutants caught", "[gx2][wordfetch]") {
    const Stats s = Run(20261222, 30000, MNone);
    u32 caught = 0;
    for (u32 m = MNone + 1; m < MCount; m++) {
        const Stats ms = Run(20261222 + m, 30000, static_cast<Mutant>(m));
        if (ms.bad)
            caught++;
        else
            std::printf("wordfetch mutant %u not caught\n", m);
    }
    std::printf("result wordfetch layouts=%llu word=%llu fetches=%llu bad=%llu mutants_caught=%u/%u\n",
                (unsigned long long)s.layouts, (unsigned long long)s.word,
                (unsigned long long)s.fetches, (unsigned long long)s.bad, caught, MCount - 1);
    CHECK(s.word > 1000);
    CHECK(s.bad == 0);
    CHECK(caught == MCount - 1);
}
