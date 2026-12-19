// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// T4: planted bugs in the direct compiler (r700::gMutant, back end 1-11, front end 20-30, picavs.h kMutants) must be
// caught by T2 or T3 on the logged programs or the first 400 directed + random programs. Mutant 7 changes no word of any
// of these programs (known since 2026-12-16), so 21 of 22 are caught.
#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <cstring>

#include "vsdirect.h"

namespace AzaharVsDirect {
namespace {

Progs Keep() {  // as gxlab i9test: the directed programs, then random programs the compiler accepts, 400 in all
    Progs keep = Directed();
    Direct d;
    for (int k = 0; keep.size() < 400; k++) {
        auto p = RandomProgram(k);
        if (!d.Compile(*p)) keep.push_back(std::move(p));
    }
    return keep;
}

// programs whose code the mutant changes
int Changed(int m, const std::vector<const Progs *> &sets, Direct &d) {
    int changed = 0;
    for (const Progs *set : sets)
        for (const auto &p : *set) {
            r700::gMutant = 0;
            if (d.Compile(*p)) continue;
            const std::vector<u8> was(d.out.prog.code, d.out.prog.code + d.out.prog.size);
            r700::gMutant = m;
            changed += d.Compile(*p) || was.size() != d.out.prog.size || std::memcmp(was.data(), d.out.prog.code, was.size());
        }
    return changed;
}

// 'T3', 'T2' or 0
char Caught(int m, const std::vector<const Progs *> &sets, Direct &d, u32 &n) {
    r700::gMutant = m;
    T2 t;
    int v = 0, hush = 100;
    n = 0;
    for (const Progs *set : sets)
        for (const auto &p : *set) {
            if (d.Compile(*p)) continue;
            n++;
            r700::ScanStats b;
            v += ScanAll(d.Get(), b, p->name, hush);
            Check(*p, d.Get(), 48, 7, t);
            if (v || t.bad) return v ? '3' : '2';
        }
    return 0;
}

}  // namespace

TEST_CASE("vsdirect T4: planted compiler bugs are caught", "[vsdirect][t4]") {
    Progs progs;
    std::string err;
    REQUIRE(LoadPrograms(DataPath("programs.txt"), progs, err));
    const Progs keep = Keep();
    const std::vector<const Progs *> sets = {&progs, &keep};
    Direct d;
    int caught = 0, total = 0;
    std::vector<int> missed;
    for (int m : i9::kMutants) {
        const int changed = Changed(m, sets, d);
        u32 n = 0;
        const char by = Caught(m, sets, d, n);
        total++;
        caught += by != 0;
        if (!by) missed.push_back(m);
        std::printf("T4 mutant %d: %s (%s, after %u programs; changes %d programs)\n", m, by ? "caught" : "NOT CAUGHT",
                    by == '3' ? "T3" : by == '2' ? "T2" : "-", n, changed);
    }
    r700::gMutant = 0;
    std::printf("T4 caught %d of %d\n", caught, total);
    CHECK(total == 22);
    CHECK(caught == 21);
    CHECK(missed == std::vector<int>{7});
}

}  // namespace AzaharVsDirect
