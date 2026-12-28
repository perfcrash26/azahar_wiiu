// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// Wii U shadowskip (Exp7; default on, shadowskip=0 turns it off): a shadow-mode draw (framebuffer
// IsShadowRendering) on the CPU vertex path is dropped before its vertices are shaded. The GX2
// renderer draws no shadow-mode draw (RasterizerGX2::DropShadowDraw in BeginDraw), so the CPU path
// only shaded vertices and built triangles that were thrown away (a Luigi profile: ~82% of its GPU thread).
//
// Only the work is skipped: the draw is routed as before (AccelerateDrawBatch, HWVS counters,
// depthpair, regcensus), and the rasterizer's side of a dropped draw (uniform sync, DRAWS counters)
// runs as before (RasterizerInterface::DropShadowBatch). A draw is dropped only when skipping
// LoadVertices leaves the primitive assembler as the CPU path would have left it:
// - not geometry-shader draws (the GS unit keeps state across draws; same rule as frameskip)
// - not with a debug context (its events), not when LoadVertices returns early (no index data) or
//   has no vertices (the rasterizer then does nothing: nothing to skip)
// - assembler empty before the draw, and List / Shader topology with a multiple of 3 vertices
//   (empty again after it); Shader topology also not with a pending winding flip (consumed by the
//   first triangle). Strips, fans and partial lists leave vertices in the assembler: kept.
// Immediate-mode vertices are not covered (each feeds the assembler).
// Pure code; tested by wiiu/tests/host/gpu/shadow_skip_test.cpp.

#include <cstdint>
#include "video_core/pica/regs_pipeline.h"

namespace Pica::ShadowSkip {

// key shadowskip (renderer_gx2 keys.cpp): on by default with the GX2 renderer only. Starts off, since
// other renderers (the software renderer of the reference runner) draw shadow-mode draws
inline bool g_on = false;

/// Dropped / kept counts for the HWVS shadowskip line (since the last line)
struct Counters {
    std::uint64_t dropped, dropped_vertices, kept;
};
inline Counters g_count{};

struct Batch {
    bool shadow;          // regs.framebuffer.IsShadowRendering()
    bool gs;              // pipeline.use_gs != No
    bool debug;           // a debug context is attached
    bool index_ok;        // LoadVertices finds the index data (else it returns early)
    std::uint32_t num_vertices;
    PipelineRegs::TriangleTopology topology; // the primitive assembler's
    bool assembler_empty; // PrimitiveAssembler::IsEmpty()
    bool winding;         // PrimitiveAssembler::HasWinding()
};

enum class Verdict : std::uint8_t {
    Draw, // not a candidate: the CPU path as before
    Drop, // skip LoadVertices; the rasterizer drops the draw (DropShadowBatch)
    Kept, // a shadow draw the key would drop, kept for the primitive assembler's state
};

constexpr Verdict Decide(bool key, const Batch& b) {
    if (!key || !b.shadow || b.gs || b.debug || !b.index_ok || b.num_vertices == 0) {
        return Verdict::Draw;
    }
    using Topology = PipelineRegs::TriangleTopology;
    const bool list = b.topology == Topology::List ||
                      (b.topology == Topology::Shader && !b.winding);
    return b.assembler_empty && list && b.num_vertices % 3 == 0 ? Verdict::Drop : Verdict::Kept;
}

} // namespace Pica::ShadowSkip
