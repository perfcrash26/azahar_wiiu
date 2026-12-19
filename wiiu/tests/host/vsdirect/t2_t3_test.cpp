// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// T2: the direct compiler's microcode (run by the R700 interpreter) against the PICA reference, and the reference
// against Azahar's PICA interpreter, on the 74 logged programs, directed and random programs with random inputs
// (0, inf, NaN, denormals, flush on / off). T3: the microcode rule checks on every program the compiler accepts.
// Sizes and numbers of gxlab's offline run of 2026-12-16 (sets=200 rand=6000).
#include <catch2/catch_test_macros.hpp>
#include <cstdio>

#include "vsdirect.h"

namespace AzaharVsDirect {
namespace {

struct Totals {
    T2 dir, ref, rdir, rref;
    int covered = 0, scan = 0, rcov = 0, rscan = 0, directedBad = 0;
};

void Show(const char *n, const T2 &t) {
    std::printf("T2 %s: runs %u, different %u, reference errors %u, interpreter quirks %u\n", n, t.runs, t.bad, t.refErr,
                t.quirks);
    for (auto &[k, c] : t.where) std::printf("   first difference in %s: %d\n", k.c_str(), c);
}

void Logged(const Progs &progs, int sets, Totals &s) {
    Direct d;
    int shown = 0;
    for (const auto &p : progs) {
        CheckRef(*p, sets, 1, s.ref);
        if (const char *why = d.Compile(*p)) { std::printf("not covered %s: %s\n", p->name.c_str(), why); continue; }
        s.covered++;
        r700::ScanStats b;
        s.scan += ScanAll(d.Get(), b, "direct " + p->name, shown);
        const std::string f = Check(*p, d.Get(), sets, 1, s.dir);
        if (!f.empty()) std::printf("T2 direct %s %s\n", p->name.c_str(), f.c_str());
    }
}

void DirectedAndRandom(int rand, Totals &s) {
    Direct d;
    int shown = 0;
    for (auto &p : Directed()) {
        const char *why = d.Compile(*p);
        r700::ScanStats b;
        T2 t;
        const int bad = why ? 1 : ScanAll(d.Get(), b, "direct " + p->name, shown);
        const std::string e = why ? why : Check(*p, d.Get(), 400, 3, t);
        std::printf("directed %s: %s, runs %u, rule violations %d, largest clause %u slots\n", p->name.c_str(),
                    e.empty() ? "equal" : e.c_str(), t.runs, bad, b.maxSlots);
        s.directedBad += bad || !e.empty();
    }
    std::map<std::string, int> reasons;
    for (int k = 0; k < rand; k++) {
        auto p = RandomProgram(k);
        if (const char *why = d.Compile(*p)) { reasons[why]++; continue; }
        s.rcov++;
        r700::ScanStats b;
        s.rscan += ScanAll(d.Get(), b, "direct " + p->name, shown);
        const std::string f = Check(*p, d.Get(), 24, 7u + u32(k), s.rdir);
        if (!f.empty()) std::printf("T2 direct %s %s\n", p->name.c_str(), f.c_str());
        CheckRef(*p, 8, 7u + u32(k), s.rref);
    }
    std::printf("random programs: %d, covered %d\n", rand, s.rcov);
    for (auto &[k, n] : reasons) std::printf("  %d x %s\n", n, k.c_str());
}

Totals Run(const Sizes &z) {
    Progs progs;
    std::string err;
    Totals s;
    REQUIRE(LoadPrograms(DataPath("programs.txt"), progs, err));
    REQUIRE(progs.size() == 74);
    Logged(progs, z.sets, s);
    DirectedAndRandom(z.rand, s);
    Show("direct microcode vs reference", s.dir);
    std::printf("T2 reference vs Azahar's interpreter: runs %u, different %u; today's GLSL rules differ in %u\n", s.ref.refAz,
                s.ref.refAzBad, s.ref.azDiffers);
    std::printf("T3 rule violations: direct %d\ncovered %d / %zu\n", s.scan, s.covered, progs.size());
    Show("random, direct vs reference", s.rdir);
    std::printf("T2 random, reference vs Azahar's interpreter: runs %u, different %u\nT3 random, violations %d\n",
                s.rref.refAz, s.rref.refAzBad, s.rscan);
    return s;
}

void Common(const Totals &s) {
    CHECK(s.covered == 74);
    CHECK(s.dir.bad == 0);
    CHECK(s.ref.refAzBad == 0);
    CHECK(s.scan == 0);
    CHECK(s.directedBad == 0);
    CHECK(s.rdir.bad == 0);
    CHECK(s.rref.refAzBad == 0);
    CHECK(s.rscan == 0);
}

}  // namespace

TEST_CASE("vsdirect T2 T3: direct microcode equals the PICA reference, no rule violations", "[vsdirect][t2][t3]") {
    const Totals s = Run(Sizes{});
    Common(s);
    CHECK(s.dir.runs == 14800);   // 74 programs x 200 input sets
    CHECK(s.rcov == 4947);        // random programs the compiler accepts, of 6000
    CHECK(s.rdir.runs == 118728); // 4947 x 24
    CHECK(s.rref.refAz == 39353);
}

}  // namespace AzaharVsDirect
