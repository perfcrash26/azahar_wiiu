// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// waitskip (core/wiiu/waitskip/waitskip_rule.h, waitskip_sigs.cpp): the loop signatures on real code from
// FE Echoes and MH Generations, on synthetic images with planted mutations, and on the census .code images
// (AZAHAR_FMV_CODE_DIR, not in the repository); the skip rule; key off = nothing planned. The hook and the
// slice end in dyncom and the PPC JIT: src/tests/core/arm/jit_ppc_diff.cpp ("guest hooks", end slice).

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "core/wiiu/waitskip/waitskip_rule.h"

using namespace AzaharWiiU::WaitSkip;

namespace {

// fe_echoes .code 0x2047c8-0x2047f8 (the player thread's loop, guest thread 18)
constexpr std::uint32_t kFeAt = 0x2047c8;
const std::vector<std::uint32_t> kFe = {0xe92d4010, 0xe1a04000, 0xe2840020, 0xebfc6cbd, 0xe5d40010,
                                        0xe3500001, 0x0a000004, 0xe1a00004, 0xeb0005f6, 0xe320f000,
                                        0xe320f000, 0xeafffff5, 0xe8bd8010};
// mh_gen .code 0x958898-0x958928 (the player worker loop, guest thread 21)
constexpr std::uint32_t kMhAt = 0x958898;
const std::vector<std::uint32_t> kMh = {
    0xe92d41f0, 0xe1a04000, 0xe1a07001, 0xe5d0007e, 0xe3500000, 0x13a06000, 0x13a05001, 0x0a00001b,
    0xe1a00004, 0xeb01ccdf, 0xe5d4007c, 0xe3500000, 0x0a000009, 0xe5c4607c, 0xe1a00004, 0xe5c4507d,
    0xeb01ccf3, 0xe2840080, 0xe320f000, 0xebe66470, 0xe320f000, 0xe320f000, 0xea000001, 0xe1a00004,
    0xeb01cceb, 0xe5d4007e, 0xe3500000, 0x0a000007, 0xe5940000, 0xe1a01007, 0xe590201c, 0xe1a00004,
    0xe12fff32, 0xe5d4007e, 0xe3500000, 0x1affffe3, 0xe8bd81f0};

/// An image of `words` words of filler (a common ARM word: mov r0,r0) loaded at base
struct Image {
    std::uint32_t base;
    std::vector<std::uint8_t> bytes;
    Image(std::uint32_t base_, std::uint32_t words) : base(base_), bytes(words * 4) {
        for (std::uint32_t i = 0; i < words; i++)
            Put(base + 4 * i, 0xe1a00000);
    }
    void Put(std::uint32_t addr, std::uint32_t w) {
        const std::size_t o = addr - base;
        bytes[o] = w & 0xFF;
        bytes[o + 1] = (w >> 8) & 0xFF;
        bytes[o + 2] = (w >> 16) & 0xFF;
        bytes[o + 3] = static_cast<std::uint8_t>(w >> 24);
    }
    void Put(std::uint32_t addr, const std::vector<std::uint32_t>& ws) {
        for (std::size_t i = 0; i < ws.size(); i++)
            Put(addr + 4 * static_cast<std::uint32_t>(i), ws[i]);
    }
    std::vector<Match> Find() const {
        return FindLoops(bytes, base);
    }
};

std::uint32_t Bl(std::uint32_t at, std::uint32_t target) {
    return 0xeb000000 | (((target - (at + 8)) >> 2) & 0xffffff);
}

} // namespace

TEST_CASE("waitskip: real loop code of FE Echoes and MH Generations", "[core][waitskip]") {
    Image fe(0x204000, 0x400);
    fe.Put(kFeAt, kFe);
    auto m = fe.Find();
    REQUIRE(m.size() == 1);
    CHECK(std::string(m[0].sig->name) == "umovie-a");
    CHECK(m[0].start == kFeAt);
    CHECK(m[0].head == 0x2047d0); // the profile's loop head

    Image mh(0x958000, 0x400);
    mh.Put(kMhAt, kMh);
    m = mh.Find();
    REQUIRE(m.size() == 1);
    CHECK(std::string(m[0].sig->name) == "umovie-b");
    CHECK(m[0].start == kMhAt);
    CHECK(m[0].head == 0x9588b8);

    // both in one image, and the loops at other addresses (BL offsets differ): still found
    Image both(0x100000, 0x800);
    both.Put(0x100100, kFe);
    both.Put(0x100800, kMh);
    m = both.Find();
    REQUIRE(m.size() == 2);
    CHECK(m[0].head == 0x100108);
    CHECK(m[1].head == 0x100820);
}

TEST_CASE("waitskip: every exact word matters, BL targets do not", "[core][waitskip]") {
    for (const Signature& s : Signatures()) {
        const std::vector<std::uint32_t>& real = std::string(s.name) == "umovie-a" ? kFe : kMh;
        REQUIRE(real.size() == s.count);
        for (std::uint32_t i = 0; i < s.count; i++) {
            Image img(0x300000, 0x100);
            img.Put(0x300040, real);
            if (s.words[i].mask == 0xFFFFFFFFu) {
                // one bit of an exact word (low, and the condition field): no match
                img.Put(0x300040 + 4 * i, real[i] ^ 0x00000004);
                CHECK(img.Find().empty());
                img.Put(0x300040 + 4 * i, real[i] ^ 0x10000000);
                CHECK(img.Find().empty());
            } else {
                // a BL elsewhere: still a match (unless it is one of the two calls that must agree)
                img.Put(0x300040 + 4 * i, Bl(0x300040 + 4 * i, 0x380000));
                const bool paired = static_cast<int>(i) == s.same_bl_a || static_cast<int>(i) == s.same_bl_b;
                CHECK(img.Find().size() == (paired ? 0u : 1u));
                // not a BL (a B): no match
                img.Put(0x300040 + 4 * i, real[i] & 0xEAFFFFFF);
                CHECK(img.Find().empty());
            }
        }
    }
}

TEST_CASE("waitskip: B's two Leave calls moved together still match", "[core][waitskip]") {
    const Signature& b = Signatures()[1];
    Image img(0x500000, 0x100);
    img.Put(0x500000, kMh);
    const std::uint32_t a_at = 0x500000 + 4 * b.same_bl_a, b_at = 0x500000 + 4 * b.same_bl_b;
    img.Put(a_at, Bl(a_at, 0x5f0000));
    img.Put(b_at, Bl(b_at, 0x5f0000));
    CHECK(img.Find().size() == 1);
}

TEST_CASE("waitskip: alignment, truncation, empty", "[core][waitskip]") {
    // a loop that starts 2 bytes in: words are read at 4-byte steps only
    std::vector<std::uint8_t> bytes(0x200, 0);
    for (std::size_t i = 0; i < kFe.size(); i++)
        for (int k = 0; k < 4; k++)
            bytes[2 + 4 * i + k] = static_cast<std::uint8_t>(kFe[i] >> (8 * k));
    CHECK(FindLoops(bytes, 0x100000).empty());
    // cut short at the end of the text
    Image img(0x100000, 13);
    img.Put(0x100000, kFe);
    CHECK(img.Find().size() == 1);
    std::vector<std::uint8_t> cut(img.bytes.begin(), img.bytes.end() - 4);
    CHECK(FindLoops(cut, 0x100000).empty());
    CHECK(FindLoops(std::vector<std::uint8_t>{}, 0x100000).empty());
}

TEST_CASE("waitskip: key off plans nothing", "[core][waitskip]") {
    Image img(0x100000, 0x800);
    img.Put(0x100100, kFe);
    img.Put(0x100800, kMh);
    CHECK(Plan(false, img.bytes.data(), img.bytes.size(), img.base).empty());
    CHECK(Plan(true, img.bytes.data(), img.bytes.size(), img.base).size() == 2);
}

TEST_CASE("waitskip: the skip rule", "[core][waitskip]") {
    LoopState s;
    const std::uint32_t sp = 0x0ffffe00, obj = 0x08001000, max = 4096;
    // first arrival: baseline; then two equal idle iterations -> skip at the second
    CHECK_FALSE(Arrive(s, sp, obj, 1000, max));
    CHECK_FALSE(Arrive(s, sp, obj, 1600, max)); // iteration 600 (nothing to compare yet)
    CHECK(Arrive(s, sp, obj, 2200, max));       // 600 again: skip
    // the slice ended; the next arrival (after the skipped ticks) always runs an iteration
    CHECK_FALSE(Arrive(s, sp, obj, 20000, max));
    CHECK(Arrive(s, sp, obj, 20600, max));       // one more equal iteration: skip again
    CHECK_FALSE(Arrive(s, sp, obj, 40000, max));
    // the event changed something: a different path (longer) -> no skip, and not on the next either
    CHECK_FALSE(Arrive(s, sp, obj, 40750, max));
    CHECK_FALSE(Arrive(s, sp, obj, 41350, max)); // 600 vs 750: still no
    CHECK(Arrive(s, sp, obj, 41950, max));       // 600 twice: skip
    // a long (working) iteration never skips, nor the one after it
    CHECK_FALSE(Arrive(s, sp, obj, 60000, max));
    CHECK_FALSE(Arrive(s, sp, obj, 260000, max)); // 200000-tick decode
    CHECK_FALSE(Arrive(s, sp, obj, 260600, max));
    CHECK(Arrive(s, sp, obj, 261200, max));
    // above max_iter, even when equal: no
    LoopState big;
    CHECK_FALSE(Arrive(big, sp, obj, 0, max));
    CHECK_FALSE(Arrive(big, sp, obj, 5000, max));
    CHECK_FALSE(Arrive(big, sp, obj, 10000, max));
    // back at the head with nothing run (d = 0): ignored, the comparison is kept
    LoopState z;
    CHECK_FALSE(Arrive(z, sp, obj, 100, max));
    CHECK_FALSE(Arrive(z, sp, obj, 700, max));
    CHECK_FALSE(Arrive(z, sp, obj, 700, max));
    CHECK(Arrive(z, sp, obj, 1300, max));
    // another thread / player object at the same head starts over
    LoopState t;
    CHECK_FALSE(Arrive(t, sp, obj, 0, max));
    CHECK_FALSE(Arrive(t, sp, obj, 600, max));
    CHECK_FALSE(Arrive(t, sp - 0x1000, obj, 1200, max));
    CHECK_FALSE(Arrive(t, sp - 0x1000, obj, 1800, max));
    CHECK(Arrive(t, sp - 0x1000, obj, 2400, max));
    CHECK_FALSE(Arrive(t, sp - 0x1000, obj + 4, 3000, max));
    // time going back (a save state loaded): starts over
    CHECK_FALSE(Arrive(t, sp - 0x1000, obj + 4, 100, max));
    CHECK_FALSE(Arrive(t, sp - 0x1000, obj + 4, 700, max));
    CHECK(Arrive(t, sp - 0x1000, obj + 4, 1300, max));
}

namespace {

/// A model of the core and the loop: slices end at the next event or after 20,000 ticks; an idle iteration
/// takes `idle` ticks; at each event `flag_at` the stop flag is set, and an iteration that sees it returns.
/// Returns the tick the loop exits and the iterations run.
struct Model {
    std::uint64_t exit_tick = 0;
    std::uint64_t iterations = 0;
    std::uint64_t skips = 0;
};
Model RunModel(bool on, std::uint64_t idle, std::uint64_t flag_at, std::uint64_t other_event_every) {
    constexpr std::uint64_t MaxSlice = 20000;
    Model m;
    LoopState s;
    std::uint64_t t = 0;
    bool flag = false;
    auto next_event = [&](std::uint64_t now) {
        std::uint64_t e = (now / other_event_every + 1) * other_event_every;
        if (!flag && flag_at > now && flag_at < e)
            e = flag_at;
        return e;
    };
    std::uint64_t slice_end = std::min(next_event(t), t + MaxSlice);
    auto advance_to = [&](std::uint64_t to) {
        // the events up to `to` fire at slice ends
        while (slice_end <= to) {
            if (slice_end >= flag_at)
                flag = true;
            slice_end = std::min(next_event(slice_end), slice_end + MaxSlice);
        }
    };
    for (int guard = 0; guard < 10'000'000; guard++) {
        // at the loop head
        if (on && Arrive(s, 0x0ffffe00, 0x08001000, t, 4096)) {
            m.skips++;
            t = slice_end; // the rest of the slice counted
            advance_to(t);
            continue;
        }
        // one iteration: reads the flag at its start
        m.iterations++;
        if (flag) {
            m.exit_tick = t;
            return m;
        }
        t += idle;
        advance_to(t);
    }
    return m;
}

} // namespace

TEST_CASE("waitskip: the loop still sees the stop flag, at the same emulated time give or take an iteration",
          "[core][waitskip]") {
    for (std::uint64_t idle : {130u, 600u}) {
        for (std::uint64_t flag_at : {50'000u, 1'234'567u, 4'470'000u}) {
            const Model off = RunModel(false, idle, flag_at, 300'000);
            const Model on = RunModel(true, idle, flag_at, 300'000);
            REQUIRE(off.exit_tick != 0);
            REQUIRE(on.exit_tick != 0);
            // key off: the first iteration that starts after the flag; key on: the one after the skip that
            // reached the flag's event (the slice ends exactly there)
            CHECK(on.exit_tick >= flag_at);
            CHECK(on.exit_tick <= off.exit_tick);
            CHECK(off.exit_tick < flag_at + idle);
            CHECK(on.skips > 0);
            CHECK(on.iterations * 10 < off.iterations); // most of the spin gone
            // deterministic
            const Model again = RunModel(true, idle, flag_at, 300'000);
            CHECK(again.exit_tick == on.exit_tick);
            CHECK(again.iterations == on.iterations);
        }
    }
}

namespace {

std::vector<std::uint8_t> LoadCode(const std::string& game) {
    const char* dir = std::getenv("AZAHAR_FMV_CODE_DIR");
    std::vector<std::uint8_t> b;
    if (!dir)
        return b;
    std::ifstream f(std::string(dir) + "/" + game + ".code.bin", std::ios::binary);
    if (f)
        b.assign(std::istreambuf_iterator<char>(f), {});
    b.resize(b.size() & ~std::size_t{3});
    return b;
}

} // namespace

TEST_CASE("waitskip: the census games' .code (AZAHAR_FMV_CODE_DIR)", "[core][waitskip][games]") {
    if (!std::getenv("AZAHAR_FMV_CODE_DIR"))
        SKIP("AZAHAR_FMV_CODE_DIR not set (game .code images are not in the repository)");
    const char* games[] = {"albw",   "bravely_default", "fe_echoes", "layton_azran", "luigi_dm",
                           "mgs3d",  "mh_gen",          "mh_stories", "mk7",         "nsmb2",
                           "oot3d",  "poke_or",         "poke_um",   "sm3dl",        "smash3ds"};
    int loaded = 0;
    for (const char* g : games) {
        const auto code = LoadCode(g);
        if (code.empty())
            continue;
        loaded++;
        const auto m = FindLoops(code, 0x100000);
        std::string line = std::string("WAITSKIP census ") + g + ":";
        for (const Match& x : m) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), " %s@%08x", x.sig->name, x.head);
            line += buf;
        }
        if (m.empty())
            line += " none";
        std::printf("%s\n", line.c_str());
        if (std::string(g) == "fe_echoes") {
            REQUIRE(m.size() == 1);
            CHECK(m[0].head == 0x2047d0);
        }
        if (std::string(g) == "mh_gen") {
            REQUIRE(m.size() == 1);
            CHECK(m[0].head == 0x9588b8);
        }
    }
    CHECK(loaded >= 2);
}
