// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 unit test of common/wiiu/op_prof.h (Exp7 fbprof: FBPROF / Y2RPROF lines): self and inclusive time of nested
// scopes, the row (context) rules, bytes and notes, the depth guard and unbalanced exits, Reset with a scope open,
// the line format; and the operation tables of video_core/wiiu/fbprof.h (wait sites in census order) and
// core/hw/y2r_prof.h (the fast path's phases in Fast::Phase order).
//   Built and run by wiiu/tests/host (wiiu_host_tests, ctest).

#include <string>
#include <catch2/catch_test_macros.hpp>
#include "common/wiiu/op_prof.h"
#include "core/hw/y2r_fast.h"
#include "core/hw/y2r_prof.h"
#include "video_core/renderer_gx2/diag/census.h"
#include "video_core/wiiu/fbprof.h"

namespace {

// a small operation set: 0 ctxA and 1 ctxB are contexts
enum : unsigned { CtxA, CtxB, Find, Copy, Ctx, Wait, Memo, NumOps };
constexpr const char* kNames[NumOps] = {"ctxa", "ctxb", "find", "copy", "ctx", "wait", "memo"};
constexpr OpProf::Unit kUnits[NumOps] = {{}, {}, {"v"}, {"KB"}, {}, {"q"}, {}};
using T = OpProf::Table<NumOps>;
T Make() {
    return T{(1u << CtxA) | (1u << CtxB)};
}

bool Has(const std::string& s, const std::string& part) {
    return s.find(part) != std::string::npos;
}

} // namespace

TEST_CASE("op_prof: self and inclusive time of nested scopes", "[fbprof]") {
    T t = Make();
    t.Enter(CtxA, 0);
    t.Enter(Find, 10);
    t.Exit(20);
    t.Enter(Copy, 30, 4096);
    t.Enter(Ctx, 40);
    t.Exit(50);
    t.Enter(Wait, 55, 3);
    t.Exit(65);
    t.Exit(70);
    t.Exit(100);
    REQUIRE(t.Depth() == 0);
    const auto& a = t.At(CtxA, CtxA);
    CHECK(a.n == 1);
    CHECK(a.incl == 100);
    CHECK(a.self == 50); // 100 - find 10 - copy 40
    CHECK(t.At(CtxA, Find).self == 10);
    CHECK(t.At(CtxA, Copy).incl == 40);
    CHECK(t.At(CtxA, Copy).self == 20); // 40 - ctx 10 - wait 10
    CHECK(t.At(CtxA, Copy).bytes == 4096);
    CHECK(t.At(CtxA, Ctx).self == 10);
    CHECK(t.At(CtxA, Wait).self == 10);
    CHECK(t.At(CtxA, Wait).bytes == 3);
    CHECK(t.Row(CtxA).n == 1);
    CHECK(t.Row(CtxA).incl == 100);
    // the self times add up to the row's inclusive time
    u64 sum = 0;
    for (unsigned o = 0; o < NumOps; o++)
        sum += t.At(CtxA, o).self;
    CHECK(sum == t.Row(CtxA).incl);
}

TEST_CASE("op_prof: rows: outermost context, none without one, nested contexts are operations", "[fbprof]") {
    T t = Make();
    // an operation with no context open: row none
    t.Enter(Find, 0);
    t.Exit(5);
    CHECK(t.At(T::kNone, Find).n == 1);
    CHECK(t.Row(T::kNone).n == 1);
    CHECK(t.Row(T::kNone).incl == 5);
    // a context inside a context: an operation of the outer row, no row of its own
    t.Enter(CtxA, 10);
    t.Enter(CtxB, 11);
    t.Enter(Copy, 12);
    t.Exit(14);
    t.Exit(20);
    t.Exit(30);
    CHECK(t.At(CtxA, CtxB).n == 1);
    CHECK(t.At(CtxA, CtxB).self == 7);
    CHECK(t.At(CtxA, Copy).n == 1);
    CHECK(t.Row(CtxB).n == 0);
    CHECK(t.At(CtxB, CtxB).n == 0);
    // a context inside a non-context outermost scope stays in row none
    t.Enter(Wait, 40);
    t.Enter(CtxB, 41);
    t.Exit(42);
    t.Exit(50);
    CHECK(t.At(T::kNone, CtxB).n == 1);
    CHECK(t.Row(T::kNone).n == 2);
    CHECK(t.Row(CtxB).n == 0);
}

TEST_CASE("op_prof: bytes, notes, depth guard, unbalanced exits, reset", "[fbprof]") {
    T t = Make();
    t.Note(Memo); // no context: row none, no time
    CHECK(t.At(T::kNone, Memo).n == 1);
    CHECK(t.At(T::kNone, Memo).incl == 0);
    t.Enter(CtxB, 0);
    t.Note(Memo, 7);
    t.Enter(Find, 1);
    t.AddBytes(5); // innermost: find
    t.AddBytes(6);
    t.Exit(2);
    t.AddBytes(100); // now ctxb
    t.Exit(3);
    CHECK(t.At(CtxB, Memo).n == 1);
    CHECK(t.At(CtxB, Memo).bytes == 7);
    CHECK(t.At(CtxB, Find).bytes == 11);
    CHECK(t.At(CtxB, CtxB).bytes == 100);

    // deeper than kDepth: the extra levels are dropped, the rest still balances
    T d = Make();
    const unsigned levels = T::kDepth + 4;
    d.Enter(CtxA, 0);
    for (unsigned i = 1; i < levels; i++)
        d.Enter(Copy, i);
    for (unsigned i = 1; i < levels; i++)
        d.Exit(100 + i);
    d.Exit(1000);
    CHECK(d.Dropped() == 4);
    CHECK(d.Depth() == 0);
    CHECK(d.Row(CtxA).n == 1);
    CHECK(d.Row(CtxA).incl == 1000);
    CHECK(d.At(CtxA, Copy).n == T::kDepth - 1);
    d.Exit(2000); // nothing open
    CHECK(d.Unbalanced() == 1);
    CHECK(d.Row(CtxA).n == 1);

    // reset with a scope open: the scope is counted when it closes, the old counts are gone
    T r = Make();
    r.Enter(CtxA, 0);
    r.Enter(Find, 1);
    r.Exit(2);
    r.Reset();
    CHECK(r.At(CtxA, Find).n == 0);
    r.Enter(Copy, 3);
    r.Exit(4);
    r.Exit(10);
    CHECK(r.At(CtxA, Copy).n == 1);
    CHECK(r.Row(CtxA).n == 1);
    CHECK(r.Row(CtxA).incl == 10);
    CHECK(r.At(CtxA, CtxA).self == 8); // 10 - find 1 (before the reset) - copy 1
}

TEST_CASE("op_prof: lines", "[fbprof]") {
    T t = Make();
    // 2 frames, 1000 ticks per ms: ctxa 2 scopes of 4 ms, ctxb 1 of 1 ms
    for (int i = 0; i < 2; i++) {
        const u64 b = i * 10000;
        t.Enter(CtxA, b);
        t.Note(Memo);
        t.Enter(Find, b + 0, 6); // visits 6 per call
        t.Exit(b + 500);
        t.Enter(Copy, b + 500, 2048);
        t.Enter(Wait, b + 1000, 4);
        t.Exit(b + 3000);
        t.Exit(b + 3500);
        t.Exit(b + 4000);
    }
    t.Enter(CtxB, 50000);
    t.Exit(51000);
    const auto lines = t.Lines("TEST", kNames, kUnits, 2, 1000.0);
    REQUIRE(lines.size() == 3);
    INFO(lines[0] << "\n" << lines[1] << "\n" << lines[2]);
    CHECK(lines[0] == "TEST f=2 ms/f=4.50 rows: ctxa 4.00 ctxb 0.50");
    // ctxa: 1 scope per frame, 4 ms per frame; by self time: wait 2.0, copy 1.0 (incl 3.0), ctxa 0.5 (incl 4.0),
    // find 0.5 (ties keep the operation order); the note last
    CHECK(Has(lines[1], "TEST ctxa n/f=1.0 ms/f=4.00"));
    CHECK(Has(lines[1], "| wait 1.0x 2.000 q=4.0"));
    CHECK(Has(lines[1], "| copy 1.0x 1.000 incl=3.000 2.0KB"));
    CHECK(Has(lines[1], "| find 1.0x 0.500 v=6.0"));
    CHECK(Has(lines[1], "| memo 1.0x"));
    CHECK(Has(lines[1], "| ctxa 1.0x 0.500 incl=4.000"));
    CHECK(lines[1].find("| wait") < lines[1].find("| copy"));
    CHECK(lines[1].find("| copy") < lines[1].find("| ctxa"));
    CHECK(lines[1].find("| find") < lines[1].find("| memo"));
    CHECK(Has(lines[2], "TEST ctxb n/f=0.5 ms/f=0.50 | ctxb 0.5x 0.500"));
    // nothing used: the header only; 0 frames does not divide by zero
    T e = Make();
    const auto none = e.Lines("TEST", kNames, kUnits, 0, 1000.0);
    REQUIRE(none.size() == 1);
    CHECK(none[0] == "TEST f=0 ms/f=0.00 rows:");
}

TEST_CASE("op_prof: fbprof and Y2R operation tables", "[fbprof]") {
    // waits: one operation per census site, in census order, after w_ring
    REQUIRE(static_cast<unsigned>(GX2::Census::WaitAt::Count) == 7);
    for (unsigned i = 0; i < 7; i++) {
        const FbProf::Op op = FbProf::WaitOp(i);
        CHECK(static_cast<unsigned>(op) == static_cast<unsigned>(FbProf::Op::WaitRing) + i);
        const std::string name = FbProf::kNames[static_cast<unsigned>(op)];
        const std::string site = GX2::Census::kWaitNames[i];
        // w_<site> without the census name's "idle_" prefix (idle = w_idle)
        const std::string expect = "w_" + (site.rfind("idle_", 0) == 0 ? site.substr(5) : site);
        CHECK(name == expect);
    }
    CHECK(static_cast<unsigned>(FbProf::Op::WaitDownload) == FbProf::kOps - 1);
    for (unsigned o = 0; o < FbProf::kOps; o++)
        CHECK(FbProf::kNames[o] != nullptr);
    CHECK(FbProf::kContexts == 9);
    // Y2R: the fast path's phases map onto the profile's operations in order
    using HW::Y2R::Fast::Phase;
    using YOp = HW::Y2R::Prof::Op;
    const auto map = [](Phase p) { return static_cast<YOp>(HW::Y2R::Prof::kFirstPhase + static_cast<unsigned>(p)); };
    CHECK(map(Phase::Plan) == YOp::Plan);
    CHECK(map(Phase::Gather) == YOp::Gather);
    CHECK(map(Phase::Kernel) == YOp::Kernel);
    CHECK(map(Phase::KernelS) == YOp::KernelS);
    CHECK(map(Phase::Hot) == YOp::Hot);
    CHECK(map(Phase::Send) == YOp::Send);
    CHECK(map(Phase::Direct) == YOp::Direct);
    CHECK(map(Phase::Staged) == YOp::Staged);
    CHECK(static_cast<unsigned>(Phase::Count) == static_cast<unsigned>(YOp::Refused) - HW::Y2R::Prof::kFirstPhase);
}
