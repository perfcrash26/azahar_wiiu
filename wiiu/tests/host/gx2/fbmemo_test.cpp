// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 unit test of rasterizer_cache/fb_memo.h (I7 gx2_fbmemo: the framebuffer lookup is reused
// while the register words it reads, its flags and the cache generation are unchanged).
// A model of what GetFramebufferSurfaces computes from the PICA registers, written from the
// register layout (not from fb_memo.h): shadow mode (0x100 bits 0-1 == 3), depth format (0x116
// bits 0-1), colour format (0x117 bits 16-18), depth / colour addresses (0x11C / 0x11D bits 0-27),
// width / height (0x11E bits 0-10 / 12-21), viewport rect (0x41 / 0x43 float24 half sizes, 0x68
// corner x bits 0-9, y bits 16-25).
// Checks:
//  1. key: register files that differ in any modelled field get different keys (a hit would
//     return the wrong targets); single-bit flips of every word 0x000-0x3FF, then random words
//  2. stamp: a stored lookup is reused only with the same key, colour / depth flags, scale and
//     cache generation; a cache change (generation) invalidates it; flags and scale too
//  3. mutants: the same checks run on planted bugs (a key word left out, a too-narrow size mask,
//     the generation or a flag ignored) must report failures
//   Built and run by wiiu/tests/host (wiiu_host_tests, ctest).
// Result line: result fbmemo flips=N bad=B overkey=O stamp_bad=S mutants_caught=M/T

#include <catch2/catch_test_macros.hpp>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <random>
#include <tuple>
#include "video_core/rasterizer_cache/fb_memo.h"

using namespace VideoCore;

namespace {

using Regs = std::array<std::uint32_t, 0x400>;
using KeyFn = std::function<FbMemo::Key(const std::uint32_t*)>;

float F24(std::uint32_t raw) { // PICA float24: 1 sign, 7 exponent (bias 63), 16 mantissa bits
    raw &= 0xFFFFFF;
    if ((raw & 0x7FFFFF) == 0)
        return 0.0f;
    const std::uint32_t sign = raw >> 23, exp = (raw >> 16) & 0x7F, mant = raw & 0xFFFF;
    float v = std::ldexp(1.0f + mant / 65536.0f, static_cast<int>(exp) - 63);
    return sign ? -v : v;
}

std::int32_t Sext10(std::uint32_t v) { return static_cast<std::int32_t>(v << 22) >> 22; }

// What the lookup's result depends on
auto Model(const Regs& r) {
    const bool shadow = (r[0x100] & 3) == 3;
    const std::uint32_t dfmt = r[0x116] & 3, cfmt = (r[0x117] >> 16) & 7;
    const std::uint32_t daddr = r[0x11C] & 0x0FFFFFFF, caddr = r[0x11D] & 0x0FFFFFFF;
    const std::uint32_t w = r[0x11E] & 0x7FF, h = (r[0x11E] >> 12) & 0x3FF;
    const std::int32_t cx = Sext10(r[0x68] & 0x3FF), cy = Sext10((r[0x68] >> 16) & 0x3FF);
    const std::int32_t vw = static_cast<std::int32_t>(F24(r[0x41]) * 2);
    const std::int32_t vh = static_cast<std::int32_t>(F24(r[0x43]) * 2);
    return std::make_tuple(shadow, dfmt, cfmt, daddr, caddr, w, h, cx, cy, vw, vh);
}

struct Counts {
    std::uint64_t flips = 0, bad = 0, overkey = 0;
};

void CheckKey(const KeyFn& key, std::mt19937& rng, Counts& c) {
    Regs base{};
    for (int round = 0; round < 200; round++) {
        for (auto& w : base)
            w = rng();
        const auto m0 = Model(base);
        const auto k0 = key(base.data());
        for (std::uint32_t word = 0; word < base.size(); word++) {
            for (int b = 0; b < 32; b += (round % 4) + 1) {
                Regs r = base;
                r[word] ^= 1u << b;
                c.flips++;
                const bool model_same = Model(r) == m0;
                const bool key_same = key(r.data()) == k0;
                if (!model_same && key_same)
                    c.bad++; // memo hit, different targets
                if (model_same && !key_same)
                    c.overkey++; // a needless miss (not a correctness issue)
            }
        }
        // random multi-word changes inside the key words
        for (int t = 0; t < 200; t++) {
            Regs r = base;
            for (std::uint32_t word : {0x100u, 0x116u, 0x117u, 0x11Cu, 0x11Du, 0x11Eu, 0x41u, 0x43u, 0x68u})
                if (rng() & 1)
                    r[word] = rng();
            c.flips++;
            if (Model(r) != m0 && key(r.data()) == k0)
                c.bad++;
        }
    }
}

using SameFn = std::function<bool(const FbMemo::Stamp&, const FbMemo::Key&, bool, bool,
                                  std::uint32_t, std::uint64_t)>;

std::uint64_t CheckStamp(const SameFn& same, std::mt19937& rng) {
    std::uint64_t bad = 0;
    for (int t = 0; t < 100000; t++) {
        FbMemo::Key k{};
        for (auto& w : k)
            w = rng();
        const bool c = rng() & 1, d = rng() & 1;
        const std::uint32_t s = 1 + rng() % 4;
        const std::uint64_t g = rng() % 8;
        FbMemo::Stamp st;
        if (same(st, k, c, d, s, g))
            bad++; // never stored (generation ~0): must not hit
        st.Set(k, c, d, s, g);
        if (!same(st, k, c, d, s, g))
            bad++; // a just-stored lookup must hit
        FbMemo::Key k2 = k;
        k2[rng() % k2.size()] ^= 1u << (rng() % 32);
        const int what = rng() % 5;
        const bool hit = same(st, what == 0 ? k2 : k, what == 1 ? !c : c, what == 2 ? !d : d,
                              what == 3 ? s + 1 : s, what == 4 ? g + 1 : g);
        if (hit)
            bad++; // any change must miss
    }
    return bad;
}

} // namespace

static int Run() {
    std::mt19937 rng(20261216);
    Counts c;
    CheckKey(FbMemo::Narrow, rng, c);
    const SameFn real_same = [](const FbMemo::Stamp& st, const FbMemo::Key& k, bool cl, bool d,
                                std::uint32_t s, std::uint64_t g) { return st.Same(k, cl, d, s, g); };
    const std::uint64_t stamp_bad = CheckStamp(real_same, rng);

    // Planted bugs: each must be caught by the checks above
    const std::array<KeyFn, 4> key_mutants = {
        [](const std::uint32_t* w) { auto k = FbMemo::Narrow(w); k[8] = 0; return k; }, // no corner
        [](const std::uint32_t* w) { auto k = FbMemo::Narrow(w); k[5] &= 0x3FF; return k; }, // size mask
        [](const std::uint32_t* w) { auto k = FbMemo::Narrow(w); k[0] = 0; return k; }, // no shadow mode
        [](const std::uint32_t* w) { auto k = FbMemo::Narrow(w); k[4] = 0; return k; }, // no colour addr
    };
    const std::array<SameFn, 3> same_mutants = {
        [](const FbMemo::Stamp& st, const FbMemo::Key& k, bool cl, bool d, std::uint32_t s,
           std::uint64_t) { return st.Same(k, cl, d, s, st.gen); }, // generation ignored
        [](const FbMemo::Stamp& st, const FbMemo::Key& k, bool, bool d, std::uint32_t s,
           std::uint64_t g) { return st.Same(k, st.color, d, s, g); }, // colour flag ignored
        [](const FbMemo::Stamp& st, const FbMemo::Key& k, bool cl, bool d, std::uint32_t,
           std::uint64_t g) { return st.Same(k, cl, d, st.scale, g); }, // scale ignored
    };
    int caught = 0, total = 0;
    for (const auto& m : key_mutants) {
        Counts mc;
        std::mt19937 r2(7);
        CheckKey(m, r2, mc);
        total++;
        caught += mc.bad > 0;
    }
    for (const auto& m : same_mutants) {
        std::mt19937 r2(7);
        total++;
        caught += CheckStamp(m, r2) > 0;
    }
    std::printf("result fbmemo flips=%llu bad=%llu overkey=%llu stamp_bad=%llu mutants_caught=%d/%d\n",
                static_cast<unsigned long long>(c.flips), static_cast<unsigned long long>(c.bad),
                static_cast<unsigned long long>(c.overkey), static_cast<unsigned long long>(stamp_bad),
                caught, total);
    return (c.bad || stamp_bad || caught != total) ? 1 : 0;
}

TEST_CASE("fb memo: keys separate every field the surface depends on", "[gx2][fbmemo]") {
    REQUIRE(Run() == 0);
}
