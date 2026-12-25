// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 / big-endian unit test of core/arm/dyncom/guest_prof_core.h (the guest-code profiler of the PC reference
// build, AZAHAR_PROF): shadow call stack at block dispatch, exclusive / inclusive / call counts per function,
// per-block counts, threads, recursion, Thumb return addresses, Reset, stores, and a random call tree against a
// model. Built and run by wiiu/tests/host (wiiu_host_tests, ctest).

#include <map>
#include <random>
#include <set>
#include <catch2/catch_test_macros.hpp>
#include "core/arm/dyncom/guest_prof_core.h"

using GuestProf::Tracker;

namespace {
// Return addresses that follow a call instruction (what the profiler reads from guest memory)
struct Calls {
    std::set<u32> after;
    bool operator()(u32 lr) const {
        return after.count(lr) != 0;
    }
};
} // namespace

TEST_CASE("guestprof: call, return, exclusive / inclusive / calls / blocks", "[guestprof]") {
    Tracker t;
    Calls c{{0x1010}};
    t.Slice(1);
    t.Block(0x1000, 0, 0, c);       // main starts (base function)
    t.Block(0x2000, 0x1010, 5, c);  // main ran 5, BL f
    REQUIRE(t.Depth() == 1);
    REQUIRE(t.FuncNow() == 0x2000);
    t.Block(0x2040, 0x1010, 12, c); // f's first block ran 7
    t.Block(0x1010, 0x1010, 15, c); // f's second block ran 3, returns
    REQUIRE(t.Depth() == 0);
    t.Block(0x1020, 0x1010, 20, c); // main ran 5 more
    REQUIRE(t.total_instrs == 20);
    REQUIRE(t.Get(1, 0x1000).excl == 10);
    REQUIRE(t.Get(1, 0x1000).incl == 20);
    REQUIRE(t.Get(1, 0x2000).excl == 10);
    REQUIRE(t.Get(1, 0x2000).incl == 10);
    REQUIRE(t.Get(1, 0x2000).calls == 1);
    REQUIRE(t.BlockCount(1, 0x1000) == 5);
    REQUIRE(t.BlockCount(1, 0x2000) == 7);
    REQUIRE(t.BlockCount(1, 0x2040) == 3);
    REQUIRE(t.BlockCount(1, 0x1010) == 5);
}

TEST_CASE("guestprof: no push without a call before LR, or with LR unchanged", "[guestprof]") {
    Tracker t;
    Calls c{{0x1010}};
    t.Slice(0);
    t.Block(0x1000, 0, 0, c);
    t.Block(0x3000, 0x1234, 4, c); // LR changed but not after a call (mov lr / pop): a branch
    REQUIRE(t.Depth() == 0);
    t.Block(0x2000, 0x1010, 6, c); // a call
    REQUIRE(t.Depth() == 1);
    t.Block(0x2100, 0x1010, 8, c); // LR unchanged: a branch inside f
    REQUIRE(t.Depth() == 1);
    REQUIRE(t.Get(0, 0x2000).calls == 1);
}

TEST_CASE("guestprof: Thumb return address, recursion counted once inclusive", "[guestprof]") {
    Tracker t;
    Calls c{{0x1011, 0x2009}};
    t.Slice(3);
    t.Block(0x1001, 0, 0, c);
    t.Block(0x2001, 0x1011, 2, c); // BL f (Thumb, LR bit 0)
    t.Block(0x2001, 0x2009, 3, c); // f calls f
    REQUIRE(t.Depth() == 2);
    t.Block(0x2009, 0x2009, 10, c); // inner f ran 7, returns (pc 0x2008|1 vs ret 0x2009)
    REQUIRE(t.Depth() == 1);
    t.Block(0x1011, 0x2009, 11, c); // outer f ran 1, returns
    REQUIRE(t.Depth() == 0);
    REQUIRE(t.Get(3, 0x2001).excl == 9);
    REQUIRE(t.Get(3, 0x2001).incl == 9); // not 16: the duplicate frame counts once
    REQUIRE(t.Get(3, 0x2001).calls == 2);
    REQUIRE(t.Get(3, 0x1001).incl == 11);
}

TEST_CASE("guestprof: threads keep their own stacks and counts; Reset keeps stacks", "[guestprof]") {
    Tracker t;
    Calls c{{0x1010, 0x5010}};
    t.Slice(1);
    t.Block(0x1000, 0, 0, c);
    t.Block(0x2000, 0x1010, 4, c); // thread 1 in f
    t.Slice(2);
    t.Block(0x5000, 0, 0, c);
    t.Block(0x6000, 0x5010, 6, c); // thread 2 in g
    t.Slice(1);                    // counts restart per slice
    t.Block(0x2010, 0x1010, 3, c); // f ran 3
    REQUIRE(t.Get(1, 0x2000).excl == 3);
    REQUIRE(t.Get(2, 0x5000).excl == 6);
    REQUIRE(t.Get(1, 0x6000).excl == 0);
    t.Reset();
    REQUIRE(t.total_instrs == 0);
    REQUIRE(t.Get(1, 0x2000).excl == 0);
    REQUIRE(t.Depth() == 1);
    t.Block(0x2020, 0x1010, 8, c);
    REQUIRE(t.Get(1, 0x2000).excl == 5);
    REQUIRE(t.Get(1, 0x1000).incl == 5);
    t.Store(true);
    t.Store(false);
    REQUIRE(t.Get(1, 0x2000).stores == 2);
    REQUIRE(t.Get(1, 0x2000).list_stores == 1);
    REQUIRE(t.list_stores == 1);
}

TEST_CASE("guestprof: stack capped at 64 frames", "[guestprof]") {
    Tracker t;
    Calls c;
    for (u32 i = 0; i < 100; i++)
        c.after.insert(0x100000 + i * 0x10 + 4);
    t.Slice(0);
    t.Block(0x1000, 0, 0, c);
    for (u32 i = 0; i < 100; i++)
        t.Block(0x200000 + i * 0x100, 0x100000 + i * 0x10 + 4, i + 1, c);
    REQUIRE(t.Depth() == 64);
    REQUIRE(t.FuncNow() == 0x200000 + 99 * 0x100);
}

TEST_CASE("guestprof: random call trees against a model", "[guestprof]") {
    std::mt19937 rng(7);
    for (int round = 0; round < 50; round++) {
        Tracker t;
        Calls c;
        // model: a stack of (func, ret); exclusive per func; inclusive per distinct func on the stack
        struct F {
            u32 func, ret;
        };
        std::vector<F> st;
        std::map<u32, u64> excl, incl, calls;
        const u32 base = 0x100000;
        t.Slice(0);
        t.Block(base, 0, 0, c);
        u32 num = 0, lr = 0, site = 0x400000;
        for (int step = 0; step < 400; step++) {
            const u32 n = 1 + rng() % 20;
            num += n;
            const u32 now = st.empty() ? base : st.back().func;
            excl[now] += n;
            std::set<u32> on{base};
            for (const F& f : st)
                on.insert(f.func);
            for (u32 f : on)
                incl[f] += n;
            const u32 r = rng() % 3;
            if (r == 0 && st.size() < 30) { // call one of 8 functions from a fresh call site
                const u32 func = 0x200000 + (rng() % 8) * 0x1000;
                site += 0x10;
                lr = site;
                c.after.insert(lr);
                st.push_back({func, lr});
                calls[func]++;
                t.Block(func, lr, num, c);
            } else if (r == 1 && !st.empty()) { // return
                const u32 ret = st.back().ret;
                st.pop_back();
                t.Block(ret, lr, num, c);
            } else { // a branch inside the current function (LR unchanged)
                t.Block((st.empty() ? base : st.back().func) + 0x40 + (rng() % 8) * 4, lr, num, c);
            }
            REQUIRE(t.Depth() == st.size());
        }
        u64 sum = 0;
        for (const auto& [f, n] : excl) {
            REQUIRE(t.Get(0, f).excl == n);
            REQUIRE(t.Get(0, f).incl == incl[f]);
            sum += n;
        }
        for (const auto& [f, n] : calls)
            REQUIRE(t.Get(0, f).calls == n);
        REQUIRE(t.total_instrs == sum);
    }
}
