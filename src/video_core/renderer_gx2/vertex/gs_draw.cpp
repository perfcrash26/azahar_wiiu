// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// gsgpu (B3, default off): geometry-shader draws on the GPU. The PICA VS and a straight-line
// point-mode GS run as one GX2 vertex shader (VsDirect::AddGs, r700/picavs.h CompileGs), drawn
// instanced: one instance per point (its attributes per instance, divisor 1), the compiler's index
// list per instance (vertex id = corner). Everything else about the draw is a hardware-vertex draw's
// (pipeline, pixel shader, framebuffer, state, uniform blocks 0 and 1); block 2 = gs_pica_data.
// Not covered (gx2_direct/gs_route.h, the compiler's rules): the CPU path, the reason counted (HWVS
// gs line). Part of vertex/hw_vertex_unit.cpp (after draw.cpp and arrays.cpp).

#include <cstring>
#include <optional>
#include <gx2/draw.h>
#include "video_core/renderer_gx2/vertex/gx2_direct/gs_route.h"
#include "video_core/renderer_gx2/vertex/gx2_direct/vs_direct.h"

namespace GX2 {

namespace {
using GsGpu::Reason;

// gs_pica_data: the GPU copy, the converted block and the GS uniforms it was made from
CachedBlock gs_block_cache{0x40000000};
Pica::Shader::Generator::VSPicaUniformData gs_shadow{};
Pica::Uniforms gs_last_uniforms{};
bool gs_last_valid = false;

bool GsOnCpu(Reason why) {
    g_count.cpu_gs++;
    g_count.gs_cpu[static_cast<u32>(why)]++;
    return false;
}

// The pipelines of a GS pair always find their vertex stage in VsDirect (AddGs); no GLSL for them
std::string NoGlsl(const void*) {
    return {};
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
    auto& gs = pica.gs_setup;
    std::optional<WiiUPerf::Scope> pipe_scope;
    pipe_scope.emplace(WiiUPerf::Sub::Gx2Pipe);
    HwDraw d{};
    d.is_indexed = is_indexed;
    FillSourceAttributes(regs, d.source_attr);
    const PicaVSConfig config{pica.regs.internal, vs};
    ExtraVSConfig extra{};
    FillExtraConfig(regs, d.source_attr, accurate_mul && g_opt.hw_accurate_mul, extra);
    u8 flags[16];
    for (u32 i = 0; i < 16; i++)
        flags[i] = static_cast<u8>(extra.load_flags[i]);
    const bool sanitize = extra.sanitize_mul != 0;
    const u64 key = GsGpu::Key(regs, config.state.program_hash, config.state.swizzle_hash,
                               gs.GetProgramCodeHash(), gs.GetSwizzleDataHash(), flags, sanitize);
    bool known = false;
    const VsDirect::GsShader* pair = VsDirect::FindGs(key, known);
    if (!known) {
        i9::VsInput vin;
        i9::GsInput gin;
        GsGpu::FillInputs(regs, vs, gs, flags, sanitize, vin, gin);
        pair = VsDirect::AddGs(key, vin, gin, config.state.program_hash, gs.GetProgramCodeHash());
    }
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
    g_count.gs_gpu++;
    g_count.gs_points += d.count;
    Vertex::g_stats.gs_draws++;
    WiiUPerf::Scope vtx_scope(WiiUPerf::Sub::Gx2Vtx);
    {
        WiiUPerf::Scope copy_scope(WiiUPerf::Sub::Gx2VtxCopy);
        BindLoaderArrays(d, *pipeline, false);
        // one point per instance: element n of each array = point n
        for (u32 s = 0; s < d.stream_count; s++) {
            d.streams[s].type = GX2_ATTRIB_INDEX_PER_INSTANCE;
            d.streams[s].aluDivisor = 1;
        }
    }
    {
        WiiUPerf::Scope fetch_scope(WiiUPerf::Sub::Gx2VtxFetch);
        BindGsDefaultAttributes(d, *pipeline);
        BindFetchShader(d);
    }
    UploadPicaUniforms(*pipeline);
    UploadGsUniforms();
    if (hw_debug_invalidate)
        stream.InvalidateAll();
    if (!g_gs_gpu_skip) { // gsgpuskip=1 (test only): everything but the draw call
        WiiUPerf::Scope draw_scope(WiiUPerf::Sub::Gx2Draw);
        GX2DrawIndexedEx(GX2_PRIMITIVE_MODE_TRIANGLES, pair->num_indices, GX2_INDEX_TYPE_U16,
                         pair->indices, 0, d.count);
    }
    // the GS state the CPU path would leave (gs_route.h)
    GsGpu::AfterDraw(gs, d.count);
    runtime.MarkBusy();
    if (hw_debug_sync)
        runtime.WaitIdle();
    Vertex::LogSummaryEvery2s(fetch_shaders.size());
    return true;
}

inline RasterizerGX2::HwPrep RasterizerGX2::PrepareGsDraw(HwDraw& d) {
    // PrepareHwDraw, with the copies one vertex per instance
    const auto info = AnalyzeVertexArray(d.is_indexed);
    if (info.Invalid())
        return HwPrep::Nothing;
    d.index_min = info.vs_input_index_min;
    d.index_max = info.vs_input_index_max;
    d.input_size = info.vs_input_size;
    d.vertex_count = d.index_max - d.index_min + 1;
    d.count = regs.pipeline.num_vertices;
    d.index_u16 = regs.pipeline.index_array.format != 0;
    d.base_address = regs.pipeline.vertex_attributes.GetPhysicalBaseAddress();
    d.index_source = d.is_indexed ? memory.GetPhysicalPointer(d.base_address + regs.pipeline.index_array.offset,
                                                              d.count * (d.index_u16 ? 2 : 1))
                                  : nullptr;
    if (d.count == 0 || (d.is_indexed && !d.index_source))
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
    const u64 input_size = static_cast<u64>(d.input_size) * d.copied / d.vertex_count;
    if (input_size > STREAM_BUFFER_SIZE / 8 || d.input_size > STREAM_BUFFER_SIZE / 8) {
        g_count.too_large++;
        return HwPrep::TooLarge;
    }
    return HwPrep::Draw;
}

inline void RasterizerGX2::BindGsDefaultAttributes(HwDraw& d, const Pipeline& pipeline) {
    // BindDefaultAttributes, but the same value for every instance and corner: per vertex, stride 0
    const auto& attributes = regs.pipeline.vertex_attributes;
    constexpr u32 default_buffer = 15;
    std::array<float, 64> defaults{};
    u32 default_count = 0;
    for (u32 i = 0; i < 16; ++i) {
        if (!attributes.IsDefaultAttribute(i))
            continue;
        const u32 reg = regs.vs.GetRegisterForAttribute(i);
        if (d.source_attr[reg] != static_cast<s32>(i))
            continue;
        const s32 location = pipeline.RegLocation(reg);
        if (location < 0 || d.stream_count >= d.streams.size())
            continue;
        const auto& value = pica.input_default_attributes[i];
        defaults[default_count * 4 + 0] = value.x.ToFloat32();
        defaults[default_count * 4 + 1] = value.y.ToFloat32();
        defaults[default_count * 4 + 2] = value.z.ToFloat32();
        defaults[default_count * 4 + 3] = value.w.ToFloat32();
        GX2AttribStream& s = d.streams[d.stream_count++];
        s.location = static_cast<u32>(location);
        s.buffer = default_buffer;
        s.offset = default_count * 16;
        s.format = GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32;
        s.type = GX2_ATTRIB_INDEX_PER_VERTEX;
        s.aluDivisor = 0;
        s.mask = Vertex::AttribMasks[4];
        s.endianSwap = GX2_ENDIAN_SWAP_DEFAULT;
        default_count++;
    }
    if (!default_count)
        return;
    const u32 size = default_count * 16;
    u8* data = stream.Allocate(size, GX2_VERTEX_BUFFER_ALIGNMENT);
    std::memcpy(data, defaults.data(), size);
    StreamBuffer::Commit(data, size, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
    GX2SetAttribBuffer(default_buffer, size, 0, data);
}

inline void RasterizerGX2::UploadGsUniforms() {
    // gs_pica_data from the GS unit's uniforms, converted again only when they changed (the VS
    // mirror and b15 write them without the dirty flags, so the uniforms themselves are compared)
    WiiUPerf::Scope uni_scope(WiiUPerf::Sub::Gx2VtxUni);
    const auto& gs = pica.gs_setup;
    u8* block = gs_last_valid && std::memcmp(static_cast<const void*>(&gs_last_uniforms),
                                             static_cast<const void*>(&gs.uniforms),
                                             sizeof(gs_last_uniforms)) == 0
                    ? gs_block_cache.Reuse(stream)
                    : nullptr;
    if (!block) {
        GsGpu::PackUniforms(gs, gs_shadow);
        block = gs_block_cache.Get(stream, &gs_shadow, sizeof(gs_shadow), GX2_INVALIDATE_MODE_UNIFORM_BLOCK);
        std::memcpy(static_cast<void*>(&gs_last_uniforms), static_cast<const void*>(&gs.uniforms),
                    sizeof(gs_last_uniforms));
        gs_last_valid = true;
    }
    GX2SetVertexUniformBlock(VsDirect::GsPicaBlock, sizeof(gs_shadow), block);
}

} // namespace GX2
