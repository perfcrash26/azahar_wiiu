// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// T5 vsloop (i9::Compiler::loops, key vsloop): programs with a jump back at the main level as a dispatch loop.
//   Luigi's Mansion DM: its 16 vertex configurations (one uber-shader, 16 entry points, gotos on b14 / b0 between shared
//   tails; data/luigi-loops.txt, VSDUMP lines of a Cemu run of a diag build with vsdump=1): not covered without vsloop,
//   covered with it, microcode = the PICA reference (T2) with no rule violations (T3), reference = Azahar's interpreter.
//   Directed loops: do-while, while with zero passes, nested loops, a break out of a loop, a PICA LOOP (aL-indexed
//   uniforms) inside a jump loop, gotos between shared tails with END in the middle; two shapes stay not covered.
//   vsloop on changes nothing for programs without a main-level jump back: same words for the 74 logged, the directed
//   and 6000 random programs.
#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <cstring>

#include "vsdirect.h"

namespace AzaharVsDirect {
namespace {

constexpr u32 R(u32 k) { return 16 + k; }  // temporary register
constexpr u32 kC0 = 32;                     // float uniform c0
u32 Op(u32 op, u32 dst, u32 s1, u32 s2, u32 desc, u32 areg = 0) { return op << 26 | dst << 21 | areg << 19 | s1 << 12 | s2 << 7 | desc; }
u32 Mov(u32 dst, u32 s1, u32 desc = 0) { return Op(0x13, dst, s1, 0, desc); }
u32 Add(u32 dst, u32 s1, u32 s2, u32 desc = 0, u32 areg = 0) { return Op(0x00, dst, s1, s2, desc, areg); }
u32 Mul(u32 dst, u32 s1, u32 s2, u32 desc = 0) { return Op(0x08, dst, s1, s2, desc); }
// cc.x = s1.x <mx> s2.x, cc.y = s1.y <my> s2.y; modes 0 EQ 1 NE 2 LT 3 LE 4 GT 5 GE
u32 Cmp(u32 s1, u32 s2, u32 mx, u32 my, u32 desc = 0) { return 0x2Eu << 26 | mx << 24 | my << 21 | s1 << 12 | s2 << 7 | desc; }
// condition: op 2 = x only, 3 = y only; taken when cc.x == refx (cc.y == refy)
u32 Jmpc(u32 dst, u32 refx, u32 refy, u32 op) { return 0x2Cu << 26 | refx << 25 | refy << 24 | op << 22 | dst << 10; }
u32 Jmpu(u32 dst, u32 b, u32 invert) { return 0x2Du << 26 | b << 22 | dst << 10 | invert; }  // taken when b == !invert
u32 Ifu(u32 dst, u32 b) { return 0x27u << 26 | b << 22 | dst << 10; }
u32 Loop(u32 dst, u32 i) { return 0x29u << 26 | i << 22 | dst << 10; }
constexpr u32 kNop = 0x21u << 26, kEnd = 0x22u << 26;

// swizzles: 0 = xyzw xyzw, mask xyzw; 1 = xyzw wwww, mask x; 2 = xyzw wwww, mask y; 3 = wwww wwww; 4 = xyzw, mask y
const std::vector<u32> kSwz = {0x1Bu << 5 | 0x1Bu << 14 | 0x1Bu << 23 | 15, 0x1Bu << 5 | 0xFFu << 14 | 0x1Bu << 23 | 8,
                               0x1Bu << 5 | 0xFFu << 14 | 0x1Bu << 23 | 4, 0xFFu << 5 | 0xFFu << 14 | 0x1Bu << 23 | 15,
                               0x1Bu << 5 | 0x1Bu << 14 | 0x1Bu << 23 | 4};

struct Case { const char *name; std::vector<u32> code; u32 main; const char *off, *on; };  // reasons; nullptr = covered

std::vector<Case> Cases() {
    return {
        // r0.x counts up from 0 by r0.w (1) while r0.x < v0.x; r1 += v1 each pass
        {"do-while", {Mov(0, 0), Add(R(0), R(0), R(0), 1), Add(R(1), R(1), 1), Cmp(R(0), 0, 2, 0), Jmpc(1, 1, 0, 2), Mov(1, R(1))},
         0, "backward jump", nullptr},
        // test first: no pass when v0.x <= 0; the jump back is unconditional (cc.x = r0.w == r0.w)
        {"while, zero passes", {Mov(0, 0), Cmp(R(0), 0, 2, 0), Jmpc(7, 0, 0, 2), Add(R(1), R(1), 1), Add(R(0), R(0), R(0), 1),
                                Cmp(R(0), R(0), 0, 0, 3), Jmpc(1, 1, 0, 2), Mov(1, R(1))},
         0, "backward jump", nullptr},
        // outer r0.x < v0.x, inner r0.y < v0.y (reset to 0 each outer pass from r2.y)
        {"nested", {Mov(0, 0), Mov(R(0), R(2), 4), Add(R(0), R(0), R(0), 2), Add(R(1), R(1), 1), Cmp(R(0), 0, 0, 2),
                    Jmpc(2, 0, 1, 3), Add(R(0), R(0), R(0), 1), Add(R(1), R(1), 2), Cmp(R(0), 0, 2, 0), Jmpc(1, 1, 0, 2),
                    Mov(1, R(1))},
         0, "backward jump", nullptr},
        // leaves the loop forward once r1.x > v2.x; r1 += v3 only when the count ran out
        {"break", {Mov(0, 0), Add(R(0), R(0), R(0), 1), Add(R(1), R(1), 1), Cmp(R(1), 2, 4, 0), Jmpc(8, 1, 0, 2),
                   Cmp(R(0), 0, 2, 0), Jmpc(1, 1, 0, 2), Add(R(1), R(1), 3), Mov(1, R(1))},
         0, "backward jump", nullptr},
        // a PICA LOOP (i0: aL-indexed uniform reads, r0.y counts its passes) inside the jump loop
        {"aL loop inside", {Mov(0, 0), Loop(3, 0), Add(R(1), kC0, R(1), 0, 3), Add(R(0), R(0), R(0), 2), Add(R(0), R(0), R(0), 1),
                            Cmp(R(0), 0, 2, 0), Jmpc(1, 1, 0, 2), Mov(1, R(1))},
         0, "backward jump", nullptr},
        // Luigi's shape: entry 9, a goto back to a shared tail (b1), gotos forward to an epilogue (b3, !b2), END inside
        {"gotos, shared tails", {Add(R(1), R(1), 1), Jmpu(6, 3, 0), Add(R(1), R(1), 2), Mov(1, R(1)), kEnd, kNop,
                                 Mul(R(1), R(1), 3), Mov(1, R(1)), kEnd, Mov(0, 0), Add(R(1), R(1), 0), Jmpu(0, 1, 0),
                                 Jmpu(6, 2, 1), Mov(1, R(1))},
         9, "backward jump", nullptr},
        // not covered either way: a jump back inside an IF side, a jump back into an IF side
        {"back inside an IF", {Mov(0, 0), Cmp(R(1), 0, 2, 0), Ifu(5, 0), Add(R(1), R(1), 1), Jmpc(3, 1, 0, 2), Mov(1, R(1))},
         0, "backward jump", "backward jump"},
        {"back into an IF", {Mov(0, 0), Ifu(4, 0), Add(R(1), R(1), 1), Add(R(1), R(1), 2), Cmp(R(1), 0, 2, 0), Jmpc(2, 1, 0, 2),
                             Mov(1, R(1))},
         0, "backward jump", "jump into an IF side or a loop body"},
    };
}

std::string Why(const char *s) { return s ? s : "covered"; }

struct Result { T2 dir, ref; int scan = 0; };

// T2 / T3 on a covered program; the reference against Azahar's interpreter
void Run(const Prog &p, Direct &d, int sets, Result &r) {
    int shown = 0;
    r700::ScanStats b;
    r.scan += ScanAll(d.Get(), b, "vsloop " + p.name, shown);
    T2 t;
    const std::string f = Check(p, d.Get(), sets, 5, t);
    std::printf("vsloop %s: %u PICA ops, %u bytes, %u gprs, stack %u, %u CF, %u ALU clauses; runs %u, different %u, reference errors %u%s%s\n",
                p.name.c_str(), d.out.picaOps, d.out.prog.size, d.out.prog.gprs, d.out.prog.stack, d.out.prog.stats.cf,
                d.out.prog.stats.aluClauses, t.runs, t.bad, t.refErr, f.empty() ? "" : ": ", f.c_str());
    r.dir.runs += t.runs; r.dir.bad += t.bad; r.dir.refErr += t.refErr;
    CheckRef(p, sets, 5, r.ref);
}

}  // namespace

TEST_CASE("vsdirect T5: Luigi's Mansion's jump-back configurations as dispatch loops", "[vsdirect][t5][vsloop]") {
    Progs logged, luigi;
    std::string err;
    REQUIRE(LoadPrograms(DataPath("programs.txt"), logged, err));  // (the varying ids)
    REQUIRE(LoadDump(DataPath("luigi-loops.txt"), "luigi", luigi, err));
    REQUIRE(luigi.size() == 16);
    Direct off, on;
    on.loops = true;
    Result r;
    for (const auto &p : luigi) {
        INFO(p->name);
        CHECK(Why(off.Compile(*p)) == "backward jump");
        const char *why = on.Compile(*p);
        CHECK(Why(why) == "covered");
        if (why) continue;
        CHECK(on.out.prog.size <= 128 * 1024);  // vs_direct's buffer with vsloop
        Run(*p, on, 200, r);
    }
    std::printf("T5 Luigi: runs %u, different %u, reference errors %u; reference vs Azahar's interpreter: runs %u, "
                "different %u; T3 violations %d\n", r.dir.runs, r.dir.bad, r.dir.refErr, r.ref.refAz, r.ref.refAzBad, r.scan);
    CHECK(r.dir.bad == 0);
    CHECK(r.scan == 0);
    CHECK(r.ref.refAzBad == 0);
    CHECK(r.dir.runs >= 16 * 150);  // endless runs (b0 && !b14 on some paths) are reference errors, not runs
}

TEST_CASE("vsdirect T5: directed jump loops", "[vsdirect][t5][vsloop]") {
    Progs logged;
    std::string err;
    REQUIRE(LoadPrograms(DataPath("programs.txt"), logged, err));
    Direct off, on;
    on.loops = true;
    for (const Case &c : Cases()) {
        INFO(c.name);
        const auto p = MakeProgram(c.name, c.code, kSwz, c.main);
        CHECK(Why(off.Compile(*p)) == Why(c.off));
        const char *why = on.Compile(*p);
        CHECK(Why(why) == Why(c.on));
        if (why) continue;
        Result r;
        Run(*p, on, 400, r);
        CHECK(r.dir.bad == 0);
        CHECK(r.scan == 0);
        CHECK(r.ref.refAzBad == 0);
        CHECK(r.dir.runs >= 300);
    }
}

TEST_CASE("vsdirect T5: vsloop on leaves programs without a jump back word for word", "[vsdirect][t5][vsloop]") {
    Progs progs;
    std::string err;
    REQUIRE(LoadPrograms(DataPath("programs.txt"), progs, err));
    for (auto &p : Directed()) progs.push_back(std::move(p));
    for (int k = 0; k < 6000; k++) progs.push_back(RandomProgram(k));
    Direct off, on;
    on.loops = true;
    int same = 0, covered = 0;
    for (const auto &p : progs) {
        INFO(p->name);
        const char *a = off.Compile(*p);
        const char *b = on.Compile(*p);
        REQUIRE(Why(a) == Why(b));
        if (a) { same++; continue; }
        covered++;
        const bool equal = off.out.prog.size == on.out.prog.size &&
                           !std::memcmp(off.out.prog.code, on.out.prog.code, off.out.prog.size) &&
                           !std::memcmp(&off.out.regs, &on.out.regs, sizeof off.out.regs) && off.out.inputs == on.out.inputs;
        CHECK(equal);
        same += equal;
    }
    std::printf("T5 vsloop on vs off: %zu programs, %d covered, %d the same\n", progs.size(), covered, same);
    CHECK(same == int(progs.size()));
}

}  // namespace AzaharVsDirect
