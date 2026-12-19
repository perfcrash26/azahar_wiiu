// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Which draws take a GPU vertex path (vspath=gx2 / glsl) and which stay on the CPU: geometry
// shaders, shadow rendering, the A/B and debug keys, depthpair, and programs the console GPU draws
// wrong. A GPU draw that fails (pipeline compiling, too large, ...) falls back here too.

#include <algorithm>
#include <array>
#include "common/logging/log.h"
#include "common/wiiu_perf.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_gx2/pixel/shared_shaders.h"
#include "video_core/renderer_gx2/pixel/standin_ps.h"
#include "video_core/renderer_gx2/vertex/glsl/pred_scan.h"
#include "video_core/renderer_gx2/vertex/hw_draw.h"
#include "video_core/renderer_gx2/vertex/hw_options.h"
#include "video_core/renderer_gx2/vertex/program_scan.h"

namespace GX2 {

using Pica::PipelineRegs;
using Vertex::g_count;
using Vertex::g_opt;

namespace Vertex {
bool g_pipeline_pending = false;
} // namespace Vertex

namespace {
// depthpair (pokegfx): geometry (vertex base, index offset, count, first vertex) drawn on the CPU
// path with depth writes keeps later draws of the same geometry on the CPU path too. Pokemon OR
// draws its models twice (a black pass with a nested-index program, CPU under hwnest, then the
// textured pass, LEQUAL): CPU and GPU positions differ by an ulp, so the textured pass lost the
// depth test in blocks (black patches on near leaves, black birds). Same path = same depth.
std::array<u64, 128> cpu_geometry{};
u32 cpu_geometry_next = 0;

u64 GeometryKey(const Pica::RegsInternal& regs, bool is_indexed) {
    const auto& p = regs.pipeline;
    return (u64{p.vertex_attributes.base_address.Value()} << 36) ^
           (u64{p.index_array.offset.Value()} << 8) ^ (u64{p.num_vertices} << 40) ^
           (u64{p.vertex_offset} << 20) ^ (is_indexed ? 1u : 2u);
}

bool KnownCpuGeometry(u64 geometry) {
    return std::find(cpu_geometry.begin(), cpu_geometry.end(), geometry) != cpu_geometry.end();
}
} // namespace

void SetDepthPair(bool on) {
    g_opt.depth_pair = on;
    cpu_geometry.fill(0);
    cpu_geometry_next = 0;
}

bool RasterizerGX2::AccelerateDrawBatch(bool is_indexed) {
    // depthpair: the geometry this draw reads
    const u64 geometry = g_opt.depth_pair ? GeometryKey(regs, is_indexed) : 0;
    const auto to_cpu = [&] {
        Vertex::g_stats.cpu_draws++;
        // A depth-writing CPU draw: later draws of this geometry follow it to the CPU path
        const auto& om = regs.framebuffer.output_merger;
        if (g_opt.depth_pair && om.depth_test_enable && om.depth_write_enable &&
            regs.framebuffer.framebuffer.allow_depth_stencil_write != 0 &&
            !KnownCpuGeometry(geometry)) {
            cpu_geometry[cpu_geometry_next++ % cpu_geometry.size()] = geometry;
        }
        return g_exp_cpuvsskip; // (cpuvsskip: dropped)
    };
    if (!g_opt.hardware_shaders || regs.pipeline.use_gs != PipelineRegs::UseGS::No) {
        g_count.cpu_gs++;
        return to_cpu();
    }
    if (!regs.lighting.disable && !g_opt.hardware_lit && !(DebugMask() & 0x80000)) {
        g_count.cpu_lighting++;
        return to_cpu();
    }
    if (regs.framebuffer.IsShadowRendering()) {
        g_count.cpu_shadow++;
        return to_cpu();
    }
    if (g_opt.depth_pair && cpu_geometry_next && KnownCpuGeometry(geometry)) {
        g_count.pair_cpu++;
        Vertex::g_stats.cpu_draws++;
        return g_exp_cpuvsskip;
    }
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Gx2Submit);
    Vertex::g_pipeline_pending = false;
    if (DrawHardwareVertices(is_indexed))
        return true;
    g_count.fallbacks++;
    if (!Vertex::g_pipeline_pending || !++g_count.pending)
        return to_cpu();
    // Compiling (gx2async): not a depthpair geometry. gx2_standin=2: while only the vertex shader
    // is missing, the CPU shades the vertices for a general pixel shader
    const bool skip =
        (g_pend_skip && !(Standin::g_standin >= 2 && pending == Pending::Vertex)) || g_exp_cpuvsskip;
    if (skip)
        CountSkipped(pending);
    else
        (SharedShaders::g_stats.cpu_pending++, Vertex::g_stats.cpu_draws++);
    return skip;
}

inline bool RasterizerGX2::HwProgramOnCpu(const Pipeline& compiled, Pica::ShaderSetup& setup, u64 vs_hash) {
    using Vertex::UsesAddressRegisters;
    using Vertex::UsesNestedIndexing;
    // addrcpu=1 (A/B): every program with address-register (MOVA/LOOP) uniform reads draws on the
    // CPU (the intro Koopalings were wrong on the console GPU while flatjmp was on; see hwaddr)
    if (g_opt.address_programs_cpu && UsesAddressRegisters(setup)) {
        g_count.addr_cpu++;
        return true;
    }
    // cpuprog / cpufix: these programs draw on the CPU
    const auto& progs = g_opt.cpu_programs;
    if (!progs.empty() && std::find(progs.begin(), progs.end(), setup.GetProgramCodeHash()) != progs.end()) {
        g_count.addr_cpu++;
        return true;
    }
    // hwnest=1: text shaders with nested indexed uniform reads draw on the CPU (console glyphs)
    if (g_opt.nested_index_cpu && UsesNestedIndexing(setup)) {
        g_count.nest_cpu++;
        return true;
    }
    if (g_opt.pred_site_cpu && compiled.program.vertex) {
        if (compiled.pred_after < 0) [[unlikely]] {
            const auto* vs = compiled.program.vertex;
            compiled.pred_after = HasPredAfterSite(vs->program, vs->size) ? 1 : 0;
            if (compiled.pred_after)
                LOG_INFO(Render, "HWPRED program {:016x} vs {:016x}: predicate site, CPU VS",
                         setup.GetProgramCodeHash(), vs_hash);
        }
        if (compiled.pred_after) {
            g_count.pred_cpu++;
            return true;
        }
    }
    // Vertex shaders CafeGLSL compiled with a deep control-flow stack (6: MK7's and NSMB2's
    // skinned models; the rest is at most 4) stay on the CPU only with hwaddr=0 (A/B)
    if (!g_opt.address_programs_on_gpu && compiled.program.vertex &&
        ((compiled.program.vertex->regs.sq_pgm_resources_vs >> 8) & 0xFF) >= Vertex::DeepStack) {
        g_count.addr_cpu++;
        return true;
    }
    return false;
}

} // namespace GX2
