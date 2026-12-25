// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// x86 / big-endian unit test of video_core/wiiu/diag/reg_census.h (regcensus, Exp7 Luigi data pass): register
// categories, exclusive time with WiiUPerf sub-buckets and nested census frames (a fixed timeline and random
// frame trees against a model), the depth limit, window sums, top-N order, line splitting and the lines.
//   Built and run by wiiu/tests/host (wiiu_host_tests, ctest).

#include <map>
#include <random>
#include <catch2/catch_test_macros.hpp>
#include "video_core/wiiu/diag/reg_census.h"

using namespace Pica::RegCensus;

namespace {
std::string Names(u32 r) {
    if (r == PICA_REG_INDEX(pipeline.trigger_draw_indexed))
        return "GPUREG_DRAWELEMENTS";
    if (r == 0x080)
        return "GPUREG_TEXUNIT_CONFIG";
    return "";
}
} // namespace

TEST_CASE("regcensus: register categories", "[regcensus]") {
    REQUIRE(Category(PICA_REG_INDEX(pipeline.trigger_draw)) == Cat::Draw);
    REQUIRE(Category(PICA_REG_INDEX(pipeline.trigger_draw_indexed)) == Cat::Draw);
    REQUIRE(Category(kDrawHw) == Cat::Draw);
    REQUIRE(Category(kCpuLoad) == Cat::Draw);
    REQUIRE(Category(kCpuTris) == Cat::Draw);
    REQUIRE(Category(kDrawGs) == Cat::Draw);
    for (u32 s : {kCpuSetup, kParPlan, kParRun, kParSubmit})
        REQUIRE(Category(s) == Cat::Draw);
    for (u32 s = kRegs; s < kSlots; s++)
        REQUIRE(SlotName(s, Names) == kPseudoNames[s - kRegs]);
    REQUIRE(Category(kImmDraw) == Cat::Imm);
    for (u32 i = 0; i < 3; i++)
        REQUIRE(Category(PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[0]) + i) == Cat::Imm);
    for (u32 i = 0; i < 8; i++) {
        REQUIRE(Category(PICA_REG_INDEX(vs.program.set_word[0]) + i) == Cat::Prog);
        REQUIRE(Category(PICA_REG_INDEX(gs.program.set_word[0]) + i) == Cat::Prog);
        REQUIRE(Category(PICA_REG_INDEX(vs.swizzle_patterns.set_word[0]) + i) == Cat::Swz);
        REQUIRE(Category(PICA_REG_INDEX(gs.swizzle_patterns.set_word[0]) + i) == Cat::Swz);
        REQUIRE(Category(PICA_REG_INDEX(vs.uniform_setup.set_value[0]) + i) == Cat::FUni);
        REQUIRE(Category(PICA_REG_INDEX(gs.uniform_setup.set_value[0]) + i) == Cat::FUni);
        REQUIRE(Category(PICA_REG_INDEX(lighting.lut_data[0]) + i) == Cat::Lut);
        REQUIRE(Category(PICA_REG_INDEX(texturing.fog_lut_data[0]) + i) == Cat::Lut);
        REQUIRE(Category(PICA_REG_INDEX(texturing.proctex_lut_data[0]) + i) == Cat::Lut);
    }
    for (u32 i = 0; i < 4; i++) {
        REQUIRE(Category(PICA_REG_INDEX(vs.int_uniforms[0]) + i) == Cat::IUni);
        REQUIRE(Category(PICA_REG_INDEX(gs.int_uniforms[0]) + i) == Cat::IUni);
    }
    REQUIRE(Category(PICA_REG_INDEX(vs.bool_uniforms)) == Cat::IUni);
    REQUIRE(Category(PICA_REG_INDEX(pipeline.command_buffer.trigger[0])) == Cat::Jump);
    REQUIRE(Category(PICA_REG_INDEX(pipeline.command_buffer.trigger[1])) == Cat::Jump);
    REQUIRE(Category(PICA_REG_INDEX(irq_request)) == Cat::Irq);
    REQUIRE(Category(PICA_REG_INDEX(pipeline.triangle_topology)) == Cat::Prim);
    REQUIRE(Category(PICA_REG_INDEX(pipeline.restart_primitive)) == Cat::Prim);
    REQUIRE(Category(PICA_REG_INDEX(pipeline.vs_default_attributes_setup.index)) == Cat::Prim);
    REQUIRE(Category(PICA_REG_INDEX(vs.output_mask)) == Cat::Prim);
    REQUIRE(Category(PICA_REG_INDEX(rasterizer.viewport_size_y)) == Cat::Plain);
    REQUIRE(Category(PICA_REG_INDEX(pipeline.num_vertices)) == Cat::Plain);
    REQUIRE(Category(kOob) == Cat::Plain);
}

TEST_CASE("regcensus: exclusive time, fixed timeline", "[regcensus]") {
    Census c;
    const u32 draw = PICA_REG_INDEX(pipeline.trigger_draw_indexed);
    // root (seq) 0..50, sub-buckets add 2 before the nested frame, 5 inside it, 3 after; nested 10..30
    c.BeginRoot(0x22e, Kind::Seq, 4, 0, 0);
    c.Begin(draw, 1, 10, 2);
    c.Begin(kDrawHw, 30, 12, 2); // second level: 12..20, 4 of the 5 sub-bucket ticks
    c.End(20, 6);
    c.End(30, 7);
    c.End(50, 10);
    REQUIRE(c.Depth() == 0);
    const auto& hw = c.w.e[kDrawHw];
    REQUIRE((hw.n == 1 && hw.words == 30 && hw.incl == 8 && hw.self == 4));
    const auto& d = c.w.e[draw];
    REQUIRE((d.n == 1 && d.words == 1 && d.incl == 20)); // own 20 - 5 = 15, minus hw's own 4
    REQUIRE(d.self == 11);
    const auto& r = c.w.e[0x22e];
    REQUIRE((r.n == 1 && r.words == 4 && r.incl == 50)); // own 50 - 10 = 40, minus the nested 15
    REQUIRE(r.self == 25);
    REQUIRE(c.w.root_self == 40);
    REQUIRE(c.w.root_incl == 50);
    REQUIRE(c.w.SelfSum() == c.w.root_self);
    REQUIRE(c.w.roots[static_cast<u32>(Kind::Seq)] == 1);
    REQUIRE(c.w.root_words == 4);
    REQUIRE(c.w.frames == 3);
    // only a root counts kinds / words
    REQUIRE(c.w.roots[static_cast<u32>(Kind::Single)] == 0);
}

TEST_CASE("regcensus: random frame trees against a model", "[regcensus]") {
    std::mt19937 rng(11);
    for (int trial = 0; trial < 200; trial++) {
        Census c;
        u64 now = 1000, perf = 0, perf_total = 0;
        std::map<u32, u64> model_self, model_incl, model_n;
        u64 model_root_own = 0, model_root_incl = 0;
        // recursive: a frame of random length with random sub-bucket time and children
        struct Gen {
            std::mt19937& rng;
            Census& c;
            u64& now;
            u64& perf;
            u64& perf_total;
            std::map<u32, u64>& self;
            std::map<u32, u64>& incl;
            std::map<u32, u64>& n;
            // returns this frame's "own" (elapsed - sub-bucket time)
            u64 Frame(int depth, bool root) {
                const u32 slot = rng() % kSlots;
                const u64 t0 = now;
                if (root)
                    c.BeginRoot(slot, static_cast<Kind>(rng() % 3), 1 + rng() % 9, now, perf);
                else
                    c.Begin(slot, 1, now, perf);
                u64 my_self = 0, sub = 0;
                const int parts = 1 + rng() % 4;
                for (int p = 0; p < parts; p++) {
                    const u32 what = rng() % 3;
                    if (what == 0) {
                        const u64 d = rng() % 50;
                        now += d;
                        my_self += d;
                    } else if (what == 1) {
                        const u64 d = rng() % 80; // a WiiUPerf sub-bucket: time and children both move
                        now += d;
                        perf += d;
                        perf_total += d;
                        sub += d;
                    } else if (depth < 4) {
                        const u64 before = now, before_perf = perf;
                        Frame(depth + 1, false);
                        (void)before, (void)before_perf;
                    }
                }
                const u64 elapsed = now - t0;
                c.End(now, perf);
                self[slot] += my_self;
                incl[slot] += elapsed;
                n[slot]++;
                (void)sub;
                return elapsed;
            }
        } gen{rng, c, now, perf, perf_total, model_self, model_incl, model_n};
        const int roots = 1 + rng() % 20;
        for (int i = 0; i < roots; i++) {
            const u64 t0 = now, p0 = perf;
            const u64 elapsed = gen.Frame(0, true);
            model_root_incl += elapsed;
            model_root_own += elapsed - (perf - p0);
            now += rng() % 7; // between roots: neither
            (void)t0;
        }
        REQUIRE(c.Depth() == 0);
        for (u32 s = 0; s < kSlots; s++) {
            REQUIRE(c.w.e[s].self == model_self[s]);
            REQUIRE(c.w.e[s].incl == model_incl[s]);
            REQUIRE(c.w.e[s].n == model_n[s]);
        }
        REQUIRE(c.w.root_self == model_root_own);
        REQUIRE(c.w.root_incl == model_root_incl);
        REQUIRE(c.w.SelfSum() == c.w.root_self);
        REQUIRE(c.w.root_incl == c.w.root_self + perf_total);
        u64 kinds = 0;
        for (u64 k : c.w.roots)
            kinds += k;
        REQUIRE(kinds == static_cast<u64>(roots));
        // categories cover every slot: their sum is the self sum
        u64 cats = 0;
        for (u64 x : c.w.CatSelf())
            cats += x;
        REQUIRE(cats == c.w.root_self);
    }
}

TEST_CASE("regcensus: depth limit and unmatched ends", "[regcensus]") {
    Census c;
    c.End(5, 0); // nothing open: ignored
    REQUIRE(c.w.frames == 0);
    const u32 deep = Census::kDepth + 3;
    for (u32 i = 0; i < deep; i++)
        c.Begin(i, 1, i, 0);
    REQUIRE(c.Depth() == deep);
    REQUIRE(c.w.dropped == 3);
    for (u32 i = deep; i-- > 0;)
        c.End(100 + i, 0);
    REQUIRE(c.Depth() == 0);
    REQUIRE(c.w.frames == Census::kDepth); // the dropped ones are not counted
    REQUIRE(c.w.root_incl == 100);         // the root: 0..100
    REQUIRE(c.w.SelfSum() == c.w.root_self);
    // a slot past the table goes to oob
    c.Begin(kSlots + 5, 1, 0, 0);
    c.End(1, 0);
    REQUIRE(c.w.e[kOob].n == 1);
}

TEST_CASE("regcensus: window sums and top order", "[regcensus]") {
    Window a, b;
    a.e[3] = {1, 2, 30, 40};
    a.e[7] = {1, 1, 30, 31};
    a.e[9] = {5, 5, 100, 120};
    a.e[kImmDraw] = {2, 2, 10, 10};
    a.roots = {1, 2, 3};
    a.wall = 10, a.lists = 2, a.list_ticks = 300, a.root_incl = 200, a.root_self = 170, a.fast_cmds = 8;
    b = a;
    b.Add(a);
    REQUIRE(b.e[9].n == 10);
    REQUIRE(b.e[9].self == 200);
    REQUIRE(b.roots[2] == 6);
    REQUIRE(b.wall == 20);
    REQUIRE(b.list_ticks == 600);
    REQUIRE(b.fast_cmds == 16);
    const auto top = a.Top(12);
    REQUIRE(top.size() == 4); // empty slots left out
    REQUIRE(top[0] == 9);
    REQUIRE(top[1] == 3); // tie at 30: lower slot first
    REQUIRE(top[2] == 7);
    REQUIRE(top[3] == kImmDraw);
    REQUIRE(a.Top(2).size() == 2);
}

TEST_CASE("regcensus: line splitting", "[regcensus]") {
    std::mt19937 rng(5);
    for (int trial = 0; trial < 300; trial++) {
        std::vector<std::string> items;
        const int n = rng() % 40;
        for (int i = 0; i < n; i++)
            items.push_back(" " + std::string(1 + rng() % 60, static_cast<char>('a' + i % 26)));
        const std::size_t max = 80 + rng() % 200;
        const auto lines = Split("REGCENSUS top", items, max);
        std::string joined, expect;
        for (const auto& it : items)
            expect += it;
        for (std::size_t k = 0; k < lines.size(); k++) {
            const std::string head = "REGCENSUS top[" + std::to_string(k + 1) + "]";
            REQUIRE(lines[k].rfind(head, 0) == 0);
            REQUIRE(lines[k].size() <= max);
            REQUIRE(lines[k].size() > head.size()); // no empty parts
            joined += lines[k].substr(head.size());
        }
        REQUIRE(joined == expect); // every item once, in order
        REQUIRE(lines.empty() == items.empty());
    }
    // an item longer than the limit: alone on its line
    const auto lines = Split("X", {" a", " " + std::string(300, 'b'), " c"}, 100);
    REQUIRE(lines.size() == 3);
    REQUIRE(lines[0] == "X[1] a");
    REQUIRE(lines[2] == "X[3] c");
}

TEST_CASE("regcensus: lines", "[regcensus]") {
    Census c;
    const u32 draw = PICA_REG_INDEX(pipeline.trigger_draw_indexed);
    // 20 roots on 20 registers, one draw with a nested hw part; ticks_per_ms 1000
    u64 t = 0;
    for (u32 i = 0; i < 20; i++) {
        c.BeginRoot(0x080 + i, Kind::Batch, 3, t, 0);
        t += 1000 * (i + 1);
        c.End(t, 0);
    }
    c.BeginRoot(draw, Kind::Single, 1, t, 0);
    c.Begin(kDrawHw, 36, t + 100, 0);
    c.End(t + 900, 500); // 800 elapsed, 500 in sub-buckets
    c.End(t + 50000, 500);
    c.w.wall = 2000 * 1000;
    c.List(300000);
    const auto lines = Lines(c.w, "REGCENSUS", 1000.0, 2.0, 12, Names, 180);
    std::size_t tops = 0, cats = 0, tots = 0;
    for (const auto& l : lines) {
        REQUIRE(l.size() <= 180);
        tops += l.rfind("REGCENSUS top[", 0) == 0;
        cats += l.rfind("REGCENSUS cat[", 0) == 0;
        tots += l.rfind("REGCENSUS tot[", 0) == 0;
    }
    REQUIRE(tops >= 2);
    REQUIRE(cats >= 1);
    REQUIRE(tots >= 1);
    std::string all;
    for (const auto& l : lines)
        all += l + "\n";
    // the draw (49.5 ms self after the nested 0.3) leads; names lose GPUREG_, unnamed are r<hex>
    REQUIRE(all.find("top[1] DRAWELEMENTS/22f n=1 w=1 s=49.2 i=50.0") != std::string::npos);
    REQUIRE(all.find(" TEXUNIT_CONFIG/080") == std::string::npos); // not in the top 12
    REQUIRE(all.find(" r093 n=1 w=3 s=20.0 i=20.0") != std::string::npos);
    REQUIRE(all.find(" draw_hw") == std::string::npos); // 0.3 ms: below the 12th (10 ms)
    {
        std::string every; // top 30: all 22 slots, the unnamed ones and the pseudo slot too
        for (const auto& l : Lines(c.w, "REGCENSUS", 1000.0, 2.0, 30, Names, 180))
            every += l + "\n";
        REQUIRE(every.find(" draw_hw n=1 w=36 s=0.3 i=0.8") != std::string::npos);
        REQUIRE(every.find(" TEXUNIT_CONFIG/080 n=1 w=3 s=1.0 i=1.0") != std::string::npos);
    }
    // totals: roots' self = 210 + 49.5 ms; wall 2 s; 21 roots; rest = list - roots' incl (none here)
    REQUIRE(all.find(" wall=2.00s") != std::string::npos);
    REQUIRE(all.find(" self=259.5ms(13.0%)") != std::string::npos);
    REQUIRE(all.find(" cmds 1/b/q=1/20/0") != std::string::npos);
    REQUIRE(all.find(" ovh~0.0ms") != std::string::npos); // 22 frames x 2 ticks
    REQUIRE(all.find(" rest=40.0ms") != std::string::npos);  // 300 - 260 ms
    REQUIRE(all.find(" draw=49.5") != std::string::npos);      // the draw category: the draw + draw_hw
    REQUIRE(all.find(" plain=210.0") != std::string::npos);
    REQUIRE(all.find("REGCENSUS est[") == std::string::npos); // nothing sampled: no est line
}

TEST_CASE("regcensus: sampled estimates", "[regcensus]") {
    Census c;
    // 40 handler calls, every 16th timed (calls 0, 16, 32) at 5 ticks each; 3 addtri calls, the first timed (7)
    u32 timed = 0;
    for (u32 i = 0; i < 40; i++) {
        const bool t = c.SampleNext(Est::Handler);
        REQUIRE(t == (i % kSampleEvery == 0));
        timed += t;
        c.Sampled(Est::Handler, t ? 5 : 0);
    }
    REQUIRE(timed == 3);
    for (u32 i = 0; i < 3; i++)
        c.Sampled(Est::AddTri, c.SampleNext(Est::AddTri) ? 7 : 0);
    REQUIRE(c.w.est_n[0] == 40);
    REQUIRE(c.w.est_ticks[0] == 3 * 5 * kSampleEvery);
    REQUIRE(c.w.est_n[1] == 3);
    REQUIRE(c.w.est_ticks[1] == 7 * kSampleEvery);
    // not frames: the self sums and the frame count do not move
    REQUIRE(c.w.SelfSum() == 0);
    REQUIRE(c.w.frames == 0);
    Window t;
    t.Add(c.w);
    t.Add(c.w);
    REQUIRE(t.est_n[0] == 80);
    REQUIRE(t.est_ticks[1] == 2 * 7 * kSampleEvery);
    c.w.wall = 1000;
    std::string all;
    for (const auto& l : Lines(c.w, "REGCENSUS", 1.0, 0.0, 12, Names, 180)) {
        REQUIRE(l.size() <= 180);
        all += l + "\n";
    }
    REQUIRE(all.find("REGCENSUS est[1] (1/16 timed, self) vtxhandler n=40 ~240.0ms addtri n=3 ~112.0ms") !=
            std::string::npos);
}

TEST_CASE("regcensus: long frames and clearing", "[regcensus]") {
    Census c;
    c.long_ticks = 100;
    c.BeginRoot(0x22e, Kind::Single, 1, 0, 0);
    c.Begin(kDrawHw, 6, 10, 0);
    c.End(200, 40); // 190 elapsed: long
    c.End(205, 40);  // the root: 205, long too
    c.BeginRoot(0x22e, Kind::Single, 1, 300, 0);
    c.End(350, 0); // 50: not long
    REQUIRE(c.w.long_frames == 2);
    REQUIRE(c.n_long == 2);
    REQUIRE((c.longs[0].slot == kDrawHw && c.longs[0].depth == 1 && c.longs[0].elapsed == 190 &&
             c.longs[0].sub == 40 && c.longs[0].self == 150));
    REQUIRE((c.longs[1].slot == 0x22e && c.longs[1].depth == 0 && c.longs[1].elapsed == 205 &&
             c.longs[1].self == 15));
    for (int i = 0; i < 20; i++) { // more than the 8 kept: counted, not kept
        c.BeginRoot(1, Kind::Single, 1, 1000, 0);
        c.End(2000, 0);
    }
    REQUIRE(c.n_long == c.longs.size());
    REQUIRE(c.w.long_frames == 22);
    std::string all;
    c.w.wall = 5000;
    for (const auto& l : Lines(c.w, "REGCENSUS", 1.0, 0.0, 12, Names, 180))
        all += l;
    REQUIRE(all.find(" long=22") != std::string::npos);
    // Clear empties every count
    c.Sampled(Est::AddTri, 3);
    c.List(9);
    c.w.Clear();
    const Window empty;
    REQUIRE(c.w.SelfSum() == 0);
    REQUIRE(c.w.long_frames == 0);
    REQUIRE(c.w.lists == 0);
    REQUIRE(c.w.est_n == empty.est_n);
    REQUIRE(c.w.est_ticks == empty.est_ticks);
    REQUIRE(c.w.roots == empty.roots);
    REQUIRE(c.w.Top(12).empty());
    REQUIRE((c.w.root_self == 0 && c.w.root_incl == 0 && c.w.frames == 0 && c.w.wall == 0));
}
