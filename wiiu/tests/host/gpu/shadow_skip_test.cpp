// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// video_core/pica/shadow_skip.h: shadowskip, which CPU-path draws are dropped before LoadVertices.
// The rule is checked against the real PrimitiveAssembler: a dropped draw must leave the assembler as
// shading its vertices would have, and the rasterizer must be told the vertex count the CPU path
// would have handed it (one triangle per 3 vertices).
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "video_core/pica/primitive_assembly.h"
#include "video_core/pica/shadow_skip.h"

using namespace Pica;
using namespace Pica::ShadowSkip;
using Topology = PipelineRegs::TriangleTopology;

namespace {

constexpr Topology kTopologies[] = {Topology::List, Topology::Strip, Topology::Fan, Topology::Shader};

Batch Make(bool shadow, bool gs, Topology topology, u32 num_vertices, bool empty = true,
           bool winding = false) {
    return Batch{.shadow = shadow,
                 .gs = gs,
                 .debug = false,
                 .index_ok = true,
                 .num_vertices = num_vertices,
                 .topology = topology,
                 .assembler_empty = empty,
                 .winding = winding};
}

struct State {
    bool empty, winding;
    bool operator==(const State&) const = default;
};

State Of(const PrimitiveAssembler& pa) {
    return {pa.IsEmpty(), pa.HasWinding()};
}

/// An assembler of this topology after `pre` vertices (and a winding flip if asked)
PrimitiveAssembler Prepared(Topology topology, u32 pre, bool winding) {
    PrimitiveAssembler pa{topology};
    pa.Reconfigure(topology);
    for (u32 i = 0; i < pre; i++)
        pa.SubmitVertex(OutputVertex{}, [](const auto&, const auto&, const auto&) {});
    if (winding)
        pa.SetWinding();
    return pa;
}

} // namespace

TEST_CASE("shadowskip: key off, every draw takes the CPU path as before", "[gpu][shadowskip]") {
    for (const bool shadow : {false, true})
        for (const bool gs : {false, true})
            for (const bool debug : {false, true})
                for (const bool index_ok : {false, true})
                    for (const Topology t : kTopologies)
                        for (const u32 n : {0u, 1u, 2u, 3u, 4u, 6u, 300u, 301u})
                            for (const bool empty : {false, true})
                                for (const bool winding : {false, true}) {
                                    Batch b = Make(shadow, gs, t, n, empty, winding);
                                    b.debug = debug;
                                    b.index_ok = index_ok;
                                    CHECK(Decide(false, b) == Verdict::Draw);
                                }
}

TEST_CASE("shadowskip: key on, only shadow-mode non-GS draws are candidates", "[gpu][shadowskip]") {
    for (const Topology t : kTopologies)
        for (const u32 n : {3u, 6u, 300u}) {
            CHECK(Decide(true, Make(false, false, t, n)) == Verdict::Draw); // not shadow
            CHECK(Decide(true, Make(false, true, t, n)) == Verdict::Draw);  // not shadow, GS
            CHECK(Decide(true, Make(true, true, t, n)) == Verdict::Draw);   // shadow GS: as frameskip
        }
    CHECK(Decide(true, Make(true, false, Topology::List, 300)) == Verdict::Drop);
    CHECK(Decide(true, Make(true, false, Topology::Shader, 300)) == Verdict::Drop);
    // the CPU path does nothing for them, so there is nothing to skip
    CHECK(Decide(true, Make(true, false, Topology::List, 0)) == Verdict::Draw);
    Batch no_index = Make(true, false, Topology::List, 300);
    no_index.index_ok = false;
    CHECK(Decide(true, no_index) == Verdict::Draw);
    Batch debug = Make(true, false, Topology::List, 300);
    debug.debug = true;
    CHECK(Decide(true, debug) == Verdict::Draw);
}

TEST_CASE("shadowskip: kept where the assembler would carry vertices", "[gpu][shadowskip]") {
    CHECK(Decide(true, Make(true, false, Topology::Strip, 300)) == Verdict::Kept);
    CHECK(Decide(true, Make(true, false, Topology::Fan, 300)) == Verdict::Kept);
    CHECK(Decide(true, Make(true, false, Topology::List, 301)) == Verdict::Kept);   // list-count
    CHECK(Decide(true, Make(true, false, Topology::List, 300, false)) == Verdict::Kept); // not empty
    CHECK(Decide(true, Make(true, false, Topology::Shader, 300, true, true)) == Verdict::Kept);
    CHECK(Decide(true, Make(true, false, Topology::List, 300, true, true)) == Verdict::Drop); // List ignores winding
}

TEST_CASE("shadowskip: a dropped draw leaves the real assembler as shading it would", "[gpu][shadowskip]") {
    u32 drops = 0, kept = 0;
    for (const Topology t : kTopologies)
        for (u32 pre = 0; pre < 5; pre++)
            for (const bool winding : {false, true})
                for (u32 n = 1; n <= 13; n++) {
                    const PrimitiveAssembler before = Prepared(t, pre, winding);
                    PrimitiveAssembler after = before;
                    u32 triangles = 0;
                    for (u32 i = 0; i < n; i++)
                        after.SubmitVertex(OutputVertex{},
                                           [&](const auto&, const auto&, const auto&) { triangles++; });
                    const Batch b = Make(true, false, before.GetTopology(), n, before.IsEmpty(),
                                         before.HasWinding());
                    const Verdict v = Decide(true, b);
                    REQUIRE(v != Verdict::Draw);
                    if (v == Verdict::Drop) {
                        drops++;
                        // same assembler state, and DropShadowBatch's vertex count = the CPU path's
                        CHECK(Of(after) == Of(before));
                        CHECK(after.GetTopology() == before.GetTopology());
                        CHECK(triangles * 3 == n);
                    } else {
                        kept++;
                        // kept: the CPU path changes the state, or starts from vertices of an earlier draw
                        CHECK((!(Of(after) == Of(before)) || !before.IsEmpty()));
                    }
                }
    CHECK(drops > 0);
    CHECK(kept > 0);
}
