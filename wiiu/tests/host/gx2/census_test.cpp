// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 unit test of diag/census.h (Exp7 MHST data pass, vcensus / wcensus): the copy reason order over
// every fact combination, the reuse tracker (first / same / changed, per address AND size, bounded),
// the streammb key (core/stream_size.h),
// the per-frame lines' sums, and the wait window's top callers.
//   Built and run by wiiu/tests/host (wiiu_host_tests, ctest).

#include <catch2/catch_test_macros.hpp>
#include <random>
#include "video_core/renderer_gx2/diag/census.h"
#include "video_core/renderer_gx2/core/stream_size.h"

using namespace GX2::Census;

TEST_CASE("census: copy reason is the first that applies", "[census]") {
    for (unsigned m = 0; m < 64; m++) {
        CopyFacts f;
        f.overlay = m & 1;
        f.written = m & 2;
        f.repack = m & 4;
        f.gather = m & 8;
        f.bind_refused = m & 16;
        f.tried_place = m & 32;
        const Why expect = f.overlay        ? Why::Overlay
                           : f.written      ? Why::Written
                           : f.repack       ? Why::Repack
                           : f.gather       ? Why::Gather
                           : f.bind_refused ? Why::BindFail
                           : f.tried_place  ? Why::Sibling
                                            : Why::InPlaceOff;
        REQUIRE(Classify(f) == expect);
    }
}

TEST_CASE("census: reuse tracker", "[census]") {
    ReuseTracker t(4);
    REQUIRE(t.Observe(0x1000, 64, 7) == Seen::First);
    REQUIRE(t.Observe(0x1000, 64, 7) == Seen::Same);
    REQUIRE(t.Observe(0x1000, 64, 8) == Seen::Changed);
    REQUIRE(t.Observe(0x1000, 64, 8) == Seen::Same);
    REQUIRE(t.Observe(0x1000, 32, 8) == Seen::First); // same address, other size: another range
    REQUIRE(t.Observe(0x2000, 64, 8) == Seen::First);
    REQUIRE(t.Observe(0x3000, 64, 8) == Seen::First);
    REQUIRE(t.Size() == 4);
    REQUIRE(t.Observe(0x4000, 64, 8) == Seen::First); // over the cap: cleared, then kept
    REQUIRE(t.Size() == 1);
    REQUIRE(t.Observe(0x1000, 64, 8) == Seen::First);

    // against a plain model, random traffic, no cap reached
    ReuseTracker big;
    std::unordered_map<std::uint64_t, std::uint64_t> model;
    std::mt19937 rng(7);
    for (int i = 0; i < 20000; i++) {
        const std::uint32_t addr = 0x14000000 + (rng() % 64) * 0x100, size = 16u << (rng() % 3);
        const std::uint64_t contents = rng() % 3;
        const std::uint64_t key = (std::uint64_t{addr} << 32) | size;
        const auto it = model.find(key);
        const Seen expect = it == model.end() ? Seen::First : it->second == contents ? Seen::Same : Seen::Changed;
        model[key] = contents;
        REQUIRE(big.Observe(addr, size, contents) == expect);
    }
}

TEST_CASE("census: copy window line", "[census]") {
    CopyWindow w;
    w.Copy(Why::Written, Seen::Same, 3 * 1024);
    w.Copy(Why::Written, Seen::Changed, 1024);
    w.Copy(Why::Repack, Seen::First, 4 * 1024);
    w.draws_placed = 20;
    w.draws_fellback = 4;
    w.fallback_why[static_cast<unsigned>(Why::Written)] = 4;
    REQUIRE(w.TotalArrays() == 3);
    REQUIRE(w.TotalBytes() == 8 * 1024);
    const std::string s = w.Line(2);
    INFO(s);
    REQUIRE(s.find("VCENSUS f=2 draws/f placed=10 fellback=2 untried=0 (written=2)") == 0);
    REQUIRE(s.find("copies/f 2 4KB same 38%") != std::string::npos); // 3 of 8 KB
    REQUIRE(s.find("| written 1/2KB s/c/f 2/0/0KB") != std::string::npos);
    REQUIRE(s.find("| repack 0/2KB s/c/f 0/0/2KB") != std::string::npos);
    REQUIRE(s.find("gather") == std::string::npos); // reasons with no copies are left out
}

TEST_CASE("census: wait window", "[census]") {
    WaitWindow w;
    w.Add(WaitAt::Ring, 2000);
    w.Add(WaitAt::Ring, 1000);
    w.Add(WaitAt::IdleUpload, 500, 0x02001234); // callers only for IdleOther
    for (std::uint32_t c = 1; c <= 8; c++)
        w.Add(WaitAt::IdleOther, c * 100, 0x02000000 + c);
    w.Add(WaitAt::IdleOther, 50, 0x02000008); // a known caller adds up
    const std::string s = w.Line(1);
    INFO(s);
    REQUIRE(s.find("WCENSUS f=1 per frame: total 12.0x/7.15ms") == 0);
    REQUIRE(s.find("| ring 2.0x/3.00ms") != std::string::npos);
    REQUIRE(s.find("| idle_upload 1.0x/0.50ms") != std::string::npos);
    REQUIRE(s.find("02001234") == std::string::npos);
    // the 6 callers with most time: 3..8 (8 with two waits), not 1 or 2
    REQUIRE(s.find("02000008 2.0x/0.85ms") != std::string::npos);
    REQUIRE(s.find("02000003 1.0x/0.30ms") != std::string::npos);
    REQUIRE(s.find("02000001 ") == std::string::npos);
    REQUIRE(s.find("02000002 ") == std::string::npos);
}

TEST_CASE("streammb: stream buffer size key", "[census]") {
    using GX2::StreamBufferBytes;
    REQUIRE(GX2::g_stream_buffer_bytes == 8u << 20); // the default is the old fixed size
    REQUIRE(StreamBufferBytes(8) == 8u << 20);
    REQUIRE(StreamBufferBytes(4) == 4u << 20);
    REQUIRE(StreamBufferBytes(32) == 32u << 20);
    REQUIRE(StreamBufferBytes(64) == 64u << 20);
    REQUIRE(StreamBufferBytes(0) == 8u << 20);  // not a number
    REQUIRE(StreamBufferBytes(3) == 8u << 20);  // too small: the default
    REQUIRE(StreamBufferBytes(65) == 8u << 20); // too big: the default
    REQUIRE(StreamBufferBytes(-1) == 8u << 20);
}
