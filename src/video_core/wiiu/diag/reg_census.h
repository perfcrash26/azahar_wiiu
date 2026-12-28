// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// regcensus=1 (Exp7 data pass; diag key, default off, compiled out of release builds; changes no
// emulation): the gpu_regs bucket
// (pica_core.cpp: the command processor's slow path, one WiiUPerf scope per slow-path command) by PICA
// register. Per slow-path command (a root frame, keyed by its header's register) and per special register
// a sequential write reaches (a nested frame): count, words, inclusive time and exclusive ("self") time,
// self being what no WiiUPerf sub-bucket (vsh, gx2_*, gpu_uni ...) and no nested census frame covers, the
// same notion as the bucket's own self. Pseudo slots split draws and immediate-mode vertices (nested frames
// inside the trigger / attribute registers). The roots' self sums to the gpu_regs self time (plus the
// census' own cost, estimated as "ovh").
// Pure code: the clock, the scope link and the log are in reg_census_glue.h / reg_census.cpp; tested by
// wiiu/tests/host/gpu/reg_census_test.cpp.

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>
#include <fmt/format.h>
#include "video_core/pica/regs_internal.h"

namespace Pica::RegCensus {

using u32 = std::uint32_t;
using u64 = std::uint64_t;

#ifdef CITRA_WIIU_RELEASE
inline constexpr bool g_on = false; // (diag builds only)
#else
inline bool g_on = false; // key regcensus
#endif

constexpr u32 kRegs = static_cast<u32>(RegsInternal::NUM_REGS);
// Pseudo slots after the registers (nested frames, except kOob = a header register past the file)
enum Pseudo : u32 {
    kOob = kRegs,
    kDrawHw,  // DrawArrays: rasterizer AccelerateDrawBatch (hardware vertex path, incl. its refusals)
    kDrawGs,  // DrawArrays: AccelerateGsDraw (gsgpu)
    kCpuLoad, // DrawArrays: LoadVertices (CPU vertex path: load + vertex shader + primitive assembly)
    kCpuTris, // DrawArrays: rasterizer DrawTriangles after the CPU path
    kImmDraw, // SubmitImmediate: DrawImmediate (one immediate-mode vertex)
    kCpuSetup,  // LoadVertices: shader SetupBatch + geometry pipeline setup (before the vertices)
    kParPlan,   // ParallelVs::Run: PlanWork (index walk + vertex cache)
    kParRun,    // ParallelVs::Run: the workers (this thread's share + waiting for the others)
    kParSubmit, // ParallelVs::Run: SubmitVertex of every vertex (primitive assembly + AddTriangle)
    kSlots
};
inline constexpr const char* kPseudoNames[] = {"oob",     "draw_hw",  "draw_gs", "cpu_vs",    "cpu_tris",
                                               "imm_vtx", "cpu_setup", "par_plan", "par_run", "par_submit"};
static_assert(std::size(kPseudoNames) == kSlots - kRegs);

/// What a root frame was: one word, a batch (same register, extra words) or a sequential write
enum class Kind : u32 { Single, Batch, Seq, Count };

/// Register groups (the categories line); pseudo slots count with the register they nest in
enum class Cat : u32 { Draw, Imm, Prog, Swz, FUni, IUni, Lut, Jump, Irq, Prim, Plain, Count };
inline constexpr const char* kCatNames[] = {"draw", "imm", "prog", "swz", "funi", "iuni",
                                            "lut",  "jump", "irq", "prim", "plain"};
static_assert(std::size(kCatNames) == static_cast<u32>(Cat::Count));

constexpr bool In8(u32 slot, u32 first) {
    return slot >= first && slot < first + 8;
}

constexpr Cat Category(u32 slot) {
    switch (slot) {
    case kDrawHw:
    case kDrawGs:
    case kCpuLoad:
    case kCpuTris:
    case kCpuSetup:
    case kParPlan:
    case kParRun:
    case kParSubmit:
    case PICA_REG_INDEX(pipeline.trigger_draw):
    case PICA_REG_INDEX(pipeline.trigger_draw_indexed):
        return Cat::Draw;
    case kImmDraw:
    case PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[0]):
    case PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[1]):
    case PICA_REG_INDEX(pipeline.vs_default_attributes_setup.set_value[2]):
        return Cat::Imm;
    case PICA_REG_INDEX(pipeline.command_buffer.trigger[0]):
    case PICA_REG_INDEX(pipeline.command_buffer.trigger[1]):
        return Cat::Jump;
    case PICA_REG_INDEX(irq_request):
        return Cat::Irq;
    case PICA_REG_INDEX(pipeline.triangle_topology):
    case PICA_REG_INDEX(pipeline.restart_primitive):
    case PICA_REG_INDEX(pipeline.vs_default_attributes_setup.index):
    case PICA_REG_INDEX(vs.output_mask):
        return Cat::Prim;
    case PICA_REG_INDEX(vs.bool_uniforms):
    case PICA_REG_INDEX(gs.bool_uniforms):
        return Cat::IUni;
    default:
        break;
    }
    if (In8(slot, PICA_REG_INDEX(vs.program.set_word[0])) || In8(slot, PICA_REG_INDEX(gs.program.set_word[0])))
        return Cat::Prog;
    if (In8(slot, PICA_REG_INDEX(vs.swizzle_patterns.set_word[0])) ||
        In8(slot, PICA_REG_INDEX(gs.swizzle_patterns.set_word[0])))
        return Cat::Swz;
    if (In8(slot, PICA_REG_INDEX(vs.uniform_setup.set_value[0])) ||
        In8(slot, PICA_REG_INDEX(gs.uniform_setup.set_value[0])))
        return Cat::FUni;
    if ((slot >= PICA_REG_INDEX(vs.int_uniforms[0]) && slot < PICA_REG_INDEX(vs.int_uniforms[0]) + 4) ||
        (slot >= PICA_REG_INDEX(gs.int_uniforms[0]) && slot < PICA_REG_INDEX(gs.int_uniforms[0]) + 4))
        return Cat::IUni;
    if (In8(slot, PICA_REG_INDEX(lighting.lut_data[0])) || In8(slot, PICA_REG_INDEX(texturing.fog_lut_data[0])) ||
        In8(slot, PICA_REG_INDEX(texturing.proctex_lut_data[0])))
        return Cat::Lut;
    return Cat::Plain;
}

/// Sampled estimates inside the CPU vertex path (not frames: their time is already in the slots' self; one
/// call in kSampleEvery is timed and counted kSampleEvery times, outside WiiUPerf sub-buckets)
enum class Est : u32 {
    Handler, // the vertex handler: OutputVertex from the shader output + primitive assembler (incl. addtri)
    AddTri, // rasterizer AddTriangle (HardwareVertex x3 into the stream)
    Count
};
inline constexpr const char* kEstNames[] = {"vtxhandler", "addtri"};
static_assert(std::size(kEstNames) == static_cast<u32>(Est::Count));
constexpr u32 kSampleEvery = 16;

struct Entry {
    u64 n = 0, words = 0, self = 0, incl = 0;
};

/// One window of counts (or the run total); times in clock ticks
struct Window {
    std::array<Entry, kSlots> e{};
    std::array<u64, static_cast<u32>(Kind::Count)> roots{}; // slow-path commands by kind
    u64 root_words = 0, root_self = 0, root_incl = 0;
    u64 lists = 0, list_ticks = 0, fast_cmds = 0;
    u64 frames = 0, dropped = 0; // census frames closed (for the overhead estimate); frames past the depth
    u64 long_frames = 0;         // frames of Census::long_ticks or more
    u64 wall = 0;                // ticks the window covers
    std::array<u64, static_cast<u32>(Est::Count)> est_n{}, est_ticks{}; // calls; sampled ticks x kSampleEvery

    /// Emptied in place (no ~25 KB temporary on a thread stack)
    void Clear() {
        e.fill({});
        roots.fill(0);
        root_words = root_self = root_incl = 0;
        lists = list_ticks = fast_cmds = 0;
        frames = dropped = long_frames = wall = 0;
        est_n.fill(0);
        est_ticks.fill(0);
    }
    void Add(const Window& o) {
        for (u32 i = 0; i < kSlots; i++) {
            e[i].n += o.e[i].n;
            e[i].words += o.e[i].words;
            e[i].self += o.e[i].self;
            e[i].incl += o.e[i].incl;
        }
        for (u32 k = 0; k < roots.size(); k++)
            roots[k] += o.roots[k];
        root_words += o.root_words, root_self += o.root_self, root_incl += o.root_incl;
        lists += o.lists, list_ticks += o.list_ticks, fast_cmds += o.fast_cmds;
        frames += o.frames, dropped += o.dropped, wall += o.wall, long_frames += o.long_frames;
        for (u32 k = 0; k < est_n.size(); k++)
            est_n[k] += o.est_n[k], est_ticks[k] += o.est_ticks[k];
    }
    u64 SelfSum() const {
        u64 s = 0;
        for (const auto& x : e)
            s += x.self;
        return s;
    }
    std::array<u64, static_cast<u32>(Cat::Count)> CatSelf() const {
        std::array<u64, static_cast<u32>(Cat::Count)> c{};
        for (u32 i = 0; i < kSlots; i++)
            c[static_cast<u32>(Category(i))] += e[i].self;
        return c;
    }
    /// Slots with counts, most self time first (ties: lower slot first), at most `most`
    std::vector<u32> Top(std::size_t most) const {
        std::vector<u32> v;
        for (u32 i = 0; i < kSlots; i++)
            if (e[i].n)
                v.push_back(i);
        std::stable_sort(v.begin(), v.end(), [this](u32 a, u32 b) { return e[a].self > e[b].self; });
        if (v.size() > most)
            v.resize(most);
        return v;
    }
};

/// The frame stack: Begin / End pairs, roots at depth 0. `perf` = the enclosing gpu_regs WiiUPerf scope's
/// children time so far (the time its sub-buckets took), read at both ends.
class Census {
public:
    static constexpr u32 kDepth = 8;

    void BeginRoot(u32 slot, Kind kind, u32 words, u64 now, u64 perf) {
        if (depth == 0) {
            w.roots[static_cast<u32>(kind)]++;
            w.root_words += words;
        }
        Begin(slot, words, now, perf);
    }
    void Begin(u32 slot, u32 words, u64 now, u64 perf) {
        if (depth >= kDepth) {
            w.dropped++;
            depth++;
            return;
        }
        stack[depth++] = {slot < kSlots ? slot : static_cast<u32>(kOob), words, now, perf, 0};
    }
    void End(u64 now, u64 perf) {
        if (depth == 0)
            return;
        if (--depth >= kDepth)
            return;
        const Frame& f = stack[depth];
        const u64 elapsed = now > f.t0 ? now - f.t0 : 0;
        const u64 sub = perf > f.perf0 ? perf - f.perf0 : 0;
        const u64 own = elapsed > sub ? elapsed - sub : 0;   // outside any WiiUPerf sub-bucket
        const u64 self = own > f.nested ? own - f.nested : 0; // and outside nested census frames
        Entry& x = w.e[f.slot];
        x.n++, x.words += f.words, x.self += self, x.incl += elapsed;
        w.frames++;
        if (long_ticks && elapsed >= long_ticks) { // (diag of the diag: frames this long are logged)
            w.long_frames++;
            if (n_long < longs.size())
                longs[n_long++] = {f.slot, depth, elapsed, sub, self, f.t0, now};
        }
        if (depth > 0) {
            stack[depth - 1].nested += own;
        } else {
            w.root_self += own;
            w.root_incl += elapsed;
        }
    }
    u32 Depth() const {
        return depth;
    }
    /// Whether the next call of `est` is the timed one (every kSampleEvery-th, the first included)
    bool SampleNext(Est est) const {
        return w.est_n[static_cast<u32>(est)] % kSampleEvery == 0;
    }
    /// A call of `est` done: `ticks` its time when it was the timed one (counted kSampleEvery times), else 0
    void Sampled(Est est, u64 ticks) {
        const u32 k = static_cast<u32>(est);
        w.est_n[k]++;
        w.est_ticks[k] += ticks * kSampleEvery;
    }
    void List(u64 ticks) {
        w.lists++;
        w.list_ticks += ticks;
    }

    Window w;

    /// Frames of at least long_ticks (0: off) are kept here (up to 8, until the glue logs and clears them)
    struct LongFrame {
        u32 slot, depth;
        u64 elapsed, sub, self, t0, now;
    };
    u64 long_ticks = 0;
    std::array<LongFrame, 8> longs{};
    u32 n_long = 0;

private:
    struct Frame {
        u32 slot, words;
        u64 t0, perf0, nested;
    };
    std::array<Frame, kDepth> stack{};
    u32 depth = 0;
};

/// Items joined into lines "<prefix>[k]<items>", each at most `max` bytes (an item longer than that alone)
inline std::vector<std::string> Split(const std::string& prefix, const std::vector<std::string>& items,
                                      std::size_t max = 250) {
    std::vector<std::string> out;
    std::string line;
    int part = 1;
    const auto head = [&] { return fmt::format("{}[{}]", prefix, part); };
    for (const auto& it : items) {
        if (!line.empty() && line.size() + it.size() > max) {
            out.push_back(line);
            line.clear();
            part++;
        }
        if (line.empty())
            line = head();
        line += it;
    }
    if (!line.empty())
        out.push_back(line);
    return out;
}

/// Register name without "GPUREG_" (empty: "r<hex>"), or the pseudo slot's name
template <typename NameFn>
std::string SlotName(u32 slot, NameFn&& name_of) {
    if (slot >= kRegs)
        return kPseudoNames[slot - kRegs];
    std::string n = name_of(slot);
    if (n.rfind("GPUREG_", 0) == 0)
        n = n.substr(7);
    if (n.empty())
        return fmt::format("r{:03x}", slot);
    return fmt::format("{}/{:03x}", n, slot);
}

/// The window's lines: totals, categories, the top `most` slots by self time.
/// `tag` REGCENSUS or REGCENSUS-END; `ticks_per_ms` the clock; `pair_ticks` one Begin + End's cost.
///  "<tag> tot[k] wall=..s self=..ms(..%) incl=..ms cmds 1/b/q=../../.. words=.. lists=.. rest=..ms fast_cmds=..
///   ovh~..ms drop=.."
///  "<tag> cat[k] draw=..ms ..."    (self ms per category; sums to self)
///  "<tag> top[k] NAME/id n=.. w=.. s=..ms i=..ms ..."
///  "<tag> est[k] (1/16 timed, self) vtxhandler n=.. ~..ms addtri n=.. ~..ms"   (when sampled; inside cpu_vs /
///   par_submit / imm_vtx self, not added to the totals)
template <typename NameFn>
std::vector<std::string> Lines(const Window& w, const char* tag, double ticks_per_ms, double pair_ticks,
                               std::size_t most, NameFn&& name_of, std::size_t max = 250) {
    const auto ms = [&](u64 t) { return ticks_per_ms > 0 ? t / ticks_per_ms : 0.0; };
    const double wall = ms(w.wall);
    // rest: list time outside the slow-path commands (fast path, loop, list setup; in the gpu bucket's self)
    const u64 rest = w.list_ticks > w.root_incl ? w.list_ticks - w.root_incl : 0;
    const std::vector<std::string> tot = {
        fmt::format(" wall={:.2f}s", wall / 1000.0),
        fmt::format(" self={:.1f}ms({:.1f}%)", ms(w.root_self), wall > 0 ? 100.0 * ms(w.root_self) / wall : 0.0),
        fmt::format(" incl={:.1f}ms", ms(w.root_incl)),
        fmt::format(" cmds 1/b/q={}/{}/{}", w.roots[0], w.roots[1], w.roots[2]),
        fmt::format(" words={}", w.root_words),
        fmt::format(" lists={}", w.lists),
        fmt::format(" rest={:.1f}ms", ms(rest)),
        fmt::format(" fast_cmds={}", w.fast_cmds),
        fmt::format(" ovh~{:.1f}ms", ms(static_cast<u64>(w.frames * pair_ticks))),
        fmt::format(" drop={}", w.dropped),
        fmt::format(" long={}", w.long_frames)};
    std::vector<std::string> out = Split(fmt::format("{} tot", tag), tot, max);
    std::vector<std::string> cats;
    const auto c = w.CatSelf();
    for (u32 i = 0; i < c.size(); i++)
        if (c[i])
            cats.push_back(fmt::format(" {}={:.1f}", kCatNames[i], ms(c[i])));
    if (!cats.empty())
        for (auto& l : Split(fmt::format("{} cat", tag), cats, max))
            out.push_back(std::move(l));
    std::vector<std::string> top;
    for (u32 s : w.Top(most)) {
        const Entry& x = w.e[s];
        top.push_back(fmt::format(" {} n={} w={} s={:.1f} i={:.1f}", SlotName(s, name_of), x.n, x.words, ms(x.self),
                                  ms(x.incl)));
    }
    if (!top.empty())
        for (auto& l : Split(fmt::format("{} top", tag), top, max))
            out.push_back(std::move(l));
    std::vector<std::string> est;
    for (u32 k = 0; k < w.est_n.size(); k++)
        if (w.est_n[k])
            est.push_back(fmt::format(" {} n={} ~{:.1f}ms", kEstNames[k], w.est_n[k], ms(w.est_ticks[k])));
    if (!est.empty()) {
        est.insert(est.begin(), fmt::format(" (1/{} timed, self)", kSampleEvery));
        for (auto& l : Split(fmt::format("{} est", tag), est, max))
            out.push_back(std::move(l));
    }
    return out;
}

// ---- Wii U / reference-build glue (reg_census.cpp) ----
/// The census the command processor fills (one thread: the one processing PICA lists)
Census& Get();
/// The clock (Wii U: the time base, as WiiUPerf; elsewhere steady_clock ns)
u64 Now();
/// A command list was processed (t0 = Now() at its start): its time; every 2 s the REGCENSUS lines
void ListDone(u64 t0);
/// At exit: the run's REGCENSUS-END lines
#ifdef CITRA_WIIU_RELEASE
inline void LogEnd() {} // (diag builds only)
#else
void LogEnd();
#endif

} // namespace Pica::RegCensus
