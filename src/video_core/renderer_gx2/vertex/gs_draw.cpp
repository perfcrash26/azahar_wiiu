// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// gsgpu (default 1, keys.cpp): geometry-shader draws on the GPU. The PICA VS and a straight-line
// point-mode GS run as one GX2 vertex shader (VsDirect::AddGs, r700/picavs.h CompileGs), drawn
// instanced: one instance per point (its attributes per instance, divisor 1), the compiler's index
// list per instance (vertex id = corner). Everything else about the draw is a hardware-vertex draw's
// (pipeline, pixel shader, framebuffer, state, uniform blocks 0 and 1); block 2 = gs_pica_data.
// Not covered (gx2_direct/gs_route.h, the compiler's rules): the CPU path, the reason counted (HWVS
// gs line). Part of vertex/hw_vertex_unit.cpp (after draw.cpp and arrays.cpp).

#include <cstring>
#include <optional>
#include <string>
#include <gx2/draw.h>
#include "common/logging/log.h"
#include "video_core/renderer_gx2/vertex/gx2_direct/gs_route.h"
#include "video_core/renderer_gx2/vertex/gx2_direct/vs_direct.h"

namespace GX2 {

namespace {
using GsGpu::Reason;
static_assert(std::tuple_size_v<decltype(Vertex::HwCounters::gs_cpu)> >= static_cast<u32>(Reason::Count));

// gs_pica_data: the GPU copy, the converted block and the GS uniforms it was made from
struct GsUniformCache {
    CachedBlock block{0x40000000};
    Pica::Shader::Generator::VSPicaUniformData converted{};
    Pica::Uniforms source{};
    bool valid = false;
};
GsUniformCache gs_uniforms;

bool GsOnCpu(Reason why) {
    if constexpr (Vertex::kLogCounts) {
        g_count.cpu_gs++;
        g_count.gs_cpu[static_cast<u32>(why)]++;
    }
    return false;
}

void CountGsOnGpu(u32 points) {
    if constexpr (Vertex::kLogCounts) {
        g_count.gs_gpu++;
        g_count.gs_points += points;
        Vertex::g_stats.gs_draws++;
    }
}

// The pipelines of a GS pair always find their vertex stage in VsDirect (AddGs); no GLSL for them
std::string NoGlsl(const void*) {
    return {};
}

// The draw's VS + GS shader, compiled once per key (nullptr: not covered)
const VsDirect::GsShader* GsPair(const Pica::RegsInternal& regs, Pica::ShaderSetup& vs,
                                 Pica::ShaderSetup& gs, const PicaVSConfig& config,
                                 const ExtraVSConfig& extra, u64& key) {
    u8 flags[16];
    for (u32 i = 0; i < 16; i++)
        flags[i] = static_cast<u8>(extra.load_flags[i]);
    const bool sanitize = extra.sanitize_mul != 0;
    key = GsGpu::Key(regs, config.state.program_hash, config.state.swizzle_hash,
                     gs.GetProgramCodeHash(), gs.GetSwizzleDataHash(), flags, sanitize);
    bool known = false;
    const VsDirect::GsShader* pair = VsDirect::FindGs(key, known);
    if (known)
        return pair;
    i9::VsInput vin;
    i9::GsInput gin;
    GsGpu::FillInputs(regs, vs, gs, flags, sanitize, vin, gin);
    return VsDirect::AddGs(key, vin, gin, config.state.program_hash, gs.GetProgramCodeHash());
}
} // namespace

bool RasterizerGX2::AccelerateGsDraw(bool is_indexed) {
    if (!g_opt.hardware_shaders || !VsDirect::g_on)
        return GsOnCpu(Reason::Path);
    if (const Reason why = GsGpu::Route(regs, true, pica.PrimitiveAssemblerEmpty()); why != Reason::Gpu)
        return GsOnCpu(why);
    // as the hardware-vertex route (route.cpp)
    if (!regs.lighting.disable && !g_opt.hardware_lit && !(DebugMask() & 0x80000))
        return GsOnCpu(Reason::Lighting);
    if (regs.framebuffer.IsShadowRendering())
        return GsOnCpu(Reason::Shadow);
    WiiUPerf::Scope perf_scope(WiiUPerf::Sub::Gx2Submit);
    return DrawGsOnGpu(is_indexed);
}

bool RasterizerGX2::DrawGsOnGpu(bool is_indexed) {
    auto& vs = pica.vs_setup;
    std::optional<WiiUPerf::Scope> pipe_scope;
    pipe_scope.emplace(WiiUPerf::Sub::Gx2Pipe);
    HwDraw d{};
    d.gs_instanced = true;
    d.is_indexed = is_indexed;
    FillSourceAttributes(regs, d.source_attr);
    const PicaVSConfig config{pica.regs.internal, vs};
    ExtraVSConfig extra{};
    FillExtraConfig(regs, d.source_attr, accurate_mul && g_opt.hw_accurate_mul, extra);
    u64 key = 0;
    const VsDirect::GsShader* pair = GsPair(regs, vs, pica.gs_setup, config, extra, key);
    if (!pair)
        return GsOnCpu(Reason::NotCovered);
    const Vertex::GpuProgram hw{key, nullptr, &NoGlsl, &config.state, &extra, &vs};
    const Pipeline* compiled = GetPipeline(&hw);
    if (!compiled)
        return GsOnCpu(Reason::Pending);
    if (HwProgramOnCpu(*compiled, vs, key))
        return GsOnCpu(Reason::VsOnCpu);
    pipe_scope.reset();
    if (PrepareGsDraw(d) != HwPrep::Draw)
        return GsOnCpu(Reason::NoData);
    const Pipeline* pipeline = BeginDraw(&hw);
    if (!pipeline)
        return GsOnCpu(Reason::Pending);
    debug_draws++;
    CountGsOnGpu(d.count);
    WiiUPerf::Scope vtx_scope(WiiUPerf::Sub::Gx2Vtx);
    BindGsVertices(d, *pipeline);
    UploadPicaUniforms(*pipeline);
    UploadGsUniforms();
    IssueGsDraw(*pair, d.count);
    runtime.MarkBusy();
    if (hw_debug_sync)
        runtime.WaitIdle();
    Vertex::LogSummaryEvery2s(fetch_shaders.size());
    return true;
}

inline RasterizerGX2::HwPrep RasterizerGX2::PrepareGsDraw(HwDraw& d) {
    // PrepareHwDraw, with the copies one vertex per instance
    if (!ReadDrawRange(d) || d.count == 0 || (d.is_indexed && !d.index_source))
        return HwPrep::Nothing;
    if (d.is_indexed) {
        // instance n reads the point index[n]: the points copied in draw order, repeats included
        GsGpu::InstanceSources(true, d.count, 0, d.index_source, d.index_u16, gather);
        d.use_gather = true;
        d.copied = d.count;
    } else {
        // instance n = vertex vertex_offset + n = array element n (the copy starts at index_min)
        d.copied = d.vertex_count;
    }
    return CheckCopySize(d);
}

inline void RasterizerGX2::BindGsVertices(HwDraw& d, const Pipeline& pipeline) {
    {
        WiiUPerf::Scope copy_scope(WiiUPerf::Sub::Gx2VtxCopy);
        BindLoaderArrays(d, pipeline, false);
        // one point per instance: element n of each array = point n
        for (u32 s = 0; s < d.stream_count; s++) {
            d.streams[s].type = GX2_ATTRIB_INDEX_PER_INSTANCE;
            d.streams[s].aluDivisor = 1;
        }
    }
    WiiUPerf::Scope fetch_scope(WiiUPerf::Sub::Gx2VtxFetch);
    BindDefaultAttributes(d, pipeline, true);
    BindFetchShader(d);
}

inline void RasterizerGX2::UploadGsUniforms() {
    // gs_pica_data from the GS unit's uniforms, converted again only when they changed (the VS
    // mirror and b15 write them without the dirty flags, so the uniforms themselves are compared)
    WiiUPerf::Scope uni_scope(WiiUPerf::Sub::Gx2VtxUni);
    const auto& gs = pica.gs_setup;
    auto& c = gs_uniforms;
    u8* block = c.valid && std::memcmp(static_cast<const void*>(&c.source),
                                       static_cast<const void*>(&gs.uniforms), sizeof(c.source)) == 0
                    ? c.block.Reuse(stream)
                    : nullptr;
    if (!block) {
        GsGpu::PackUniforms(gs, c.converted);
        block = c.block.Get(stream, &c.converted, sizeof(c.converted), GX2_INVALIDATE_MODE_UNIFORM_BLOCK);
        std::memcpy(static_cast<void*>(&c.source), static_cast<const void*>(&gs.uniforms),
                    sizeof(c.source));
        c.valid = true;
    }
    GX2SetVertexUniformBlock(VsDirect::GsPicaBlock, sizeof(c.converted), block);
}

inline void RasterizerGX2::IssueGsDraw(const VsDirect::GsShader& pair, u32 instances) {
    if (hw_debug_invalidate)
        stream.InvalidateAll();
    if (!g_gs_gpu_skip) { // gsgpuskip=1 (test only): everything but the draw call
        WiiUPerf::Scope draw_scope(WiiUPerf::Sub::Gx2Draw);
        GX2DrawIndexedEx(GX2_PRIMITIVE_MODE_TRIANGLES, pair.num_indices, GX2_INDEX_TYPE_U16,
                         pair.indices, 0, instances);
    }
    // the GS state the CPU path would leave (gs_route.h)
    GsGpu::AfterDraw(pica.gs_setup, instances);
}

void Vertex::LogGsCounts() {
    // HWVS gs: geometry-shader draws on the GPU and the reasons of those left on the CPU
    if constexpr (Vertex::kLogCounts) {
        auto& c = g_count;
        u64 cpu = 0;
        const std::string why = GsGpu::CpuReasons(c.gs_cpu.data(), cpu);
        if (c.gs_gpu || cpu)
            LOG_INFO(Render, "HWVS gs: gpu draws {} ({} points), cpu draws {}{}", c.gs_gpu,
                     c.gs_points, cpu, why);
        c.gs_gpu = c.gs_points = 0;
        c.gs_cpu.fill(0);
    }
}

} // namespace GX2
