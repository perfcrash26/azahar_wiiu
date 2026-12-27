// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// PICA vertex shaders on the Wii U GPU (vspath=gx2 / glsl). Instead of PicaCore loading every
// vertex and running the PICA shader on the CPU (13-53% of a game's time on the console), the
// draw's vertex arrays go to GX2 as they are and the PICA program runs there, compiled to GX2
// microcode directly or through GLSL and CafeGLSL (vertex_path.h). A draw: the vertex shader
// configuration, its pipeline, the vertex data (arrays.cpp), the PICA uniforms, the draw call.

#include <algorithm>
#include <bit>
#include <cstring>
#include <optional>
#include <coreinit/time.h>
#include <gx2/draw.h>
#include <gx2/mem.h>
#include "common/hash.h"
#include "common/logging/log.h"
#include "common/wiiu_perf.h"
#include "core/memory.h"
#include "video_core/pica/pica_core.h"
#include "video_core/pica/shadow_skip.h"
#include "video_core/renderer_gx2/diag/draw_counters.h"
#include "video_core/renderer_gx2/diag/vertex_debug.h"
#include "video_core/renderer_gx2/vertex/attrib_format.h"
#include "video_core/renderer_gx2/vertex/hw_draw.h"
#include "video_core/renderer_gx2/vertex/hw_options.h"
#include "video_core/shader/generator/glsl_shader_gen.h"
#include "video_core/shader/generator/shader_gen.h"
#include "video_core/wiiu_meas.h"
#include "video_core/renderer_gx2/diag/census.h"
#include "video_core/renderer_gx2/vertex/vcache_gx2.h"

namespace GX2 {

using Pica::PipelineRegs;
using Vertex::g_count;
using Vertex::g_opt;
using namespace Pica::Shader::Generator;

namespace {

// What the GLSL generator of a hardware vertex shader reads (Vertex::GpuProgram::gen_ctx)
struct GlslSource {
    Pica::ShaderSetup* setup;
    const PicaVSConfig* config;
    const ExtraVSConfig* extra;
    u64 vs_hash;
    bool lit; // PICA lighting on (glsldump file names)
};

std::string GenerateGlsl(const void* ctx) {
    const auto& s = *static_cast<const GlslSource*>(ctx);
    std::string source = GLSL::GenerateVertexShader(*s.setup, *s.config, *s.extra);
    if ((g_opt.dump_vertex_glsl || !g_opt.glsl_variant.empty()) && !source.empty())
        source = VertexDebug::GlslOverride(std::move(source), *s.setup, s.vs_hash, s.lit);
    return source.empty() ? source : std::string{GLSL_PREAMBLE} + source;
}

void FillSourceAttributes(const Pica::RegsInternal& regs, std::array<s32, 16>& source_attr) {
    source_attr.fill(-1);
    for (u32 attr = 0; attr <= regs.vs.max_input_attribute_index; ++attr)
        source_attr[regs.vs.GetRegisterForAttribute(attr)] = static_cast<s32>(attr);
}

void FillExtraConfig(const Pica::RegsInternal& regs, const std::array<s32, 16>& source_attr,
                     bool sanitize_mul, ExtraVSConfig& extra) {
    const auto& attributes = regs.pipeline.vertex_attributes;
    extra.use_clip_planes = false;
    extra.use_geometry_shader = false;
    extra.sanitize_mul = sanitize_mul;
    extra.separable_shader = false;
    extra.load_flags.fill(AttribLoadFlags::Float);
    if (!g_opt.int_attributes)
        return;
    // 8/16-bit inputs fetched as integers and converted in the shader (GX2's scaled fetch came out
    // normalized: MK7's vertex colours, x/255 in the shader, were black)
    for (u32 reg = 0; reg < 16; ++reg) {
        const s32 a = source_attr[reg];
        if (a < 0 || attributes.IsDefaultAttribute(a) || attributes.GetNumElements(a) == 0)
            continue;
        const auto format = attributes.GetFormat(a);
        if (format == PipelineRegs::VertexAttributeFormat::FLOAT)
            continue;
        extra.load_flags[reg] = format == PipelineRegs::VertexAttributeFormat::UBYTE
                                    ? AttribLoadFlags::Uint
                                    : AttribLoadFlags::Sint;
        if (attributes.GetNumElements(a) < 4)
            extra.load_flags[reg] |= AttribLoadFlags::OneW;
    }
}

// The vertex shader key hash. vsmemo: same config and extra bytes as the previous draw: the same hash
u64 VsKeyHash(const PicaVSConfig& config, const ExtraVSConfig& extra) {
    static PicaVSConfig memo_config;
    static ExtraVSConfig memo_extra{};
    static u64 memo_vs_hash = 0;
    static bool memo_vs_valid = false;
    if (g_vs_memo && memo_vs_valid &&
        std::memcmp(&memo_config.state, &config.state, sizeof(config.state)) == 0 &&
        std::memcmp(&memo_extra, &extra, sizeof(extra)) == 0)
        return memo_vs_hash;
    const u64 vs_hash = Common::HashCombine(config.Hash(), Common::ComputeHash64(&extra, sizeof(extra)));
    if (g_vs_memo) {
        memo_config = config;
        memo_extra = extra;
        memo_vs_hash = vs_hash;
        memo_vs_valid = true;
    }
    return vs_hash;
}

bool Contains(const std::vector<u64>& list, u64 value) {
    return !list.empty() && std::find(list.begin(), list.end(), value) != list.end();
}

/// vcacheidx (vertex/vcache.h): the index buffer made from these guest indices before (null: copy
/// as before); a new one is flushed here
template <class Fill>
const void* CachedIndices(const VCache::Key& key, const u8* source, u32 size, Fill&& fill) {
    const VCache::Use kept = VCache::Instance().GetMade(key, source, size, fill);
    if (kept.buffer && kept.written) {
        StreamBuffer::Commit(kept.buffer, size + VCache::kTail, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
        WiiUMeas::IndexBytes(size);
    }
    return kept.buffer;
}

} // namespace

bool RasterizerGX2::DrawHardwareVertices(bool is_indexed) {
    auto& setup = pica.vs_setup;
    std::optional<WiiUPerf::Scope> pipe_scope;
    pipe_scope.emplace(WiiUPerf::Sub::Gx2Pipe);
    HwDraw d{};
    d.is_indexed = is_indexed;
    FillSourceAttributes(regs, d.source_attr);
    const PicaVSConfig config{pica.regs.internal, setup};
    ExtraVSConfig extra{};
    FillExtraConfig(regs, d.source_attr, accurate_mul && g_opt.hw_accurate_mul, extra); // hwmul=0: plain
    const u64 vs_hash = VsKeyHash(config, extra);
    // cpuvs=<hash>[,<hash>...] (debug): these shader configurations (the hash in glsldump's file
    // names, after the program) draw on the CPU, to find which one draws wrong on the console
    if (Contains(g_opt.cpu_vs_hashes, vs_hash)) {
        g_count.addr_cpu++;
        return false;
    }
    const GlslSource glsl{&setup, &config, &extra, vs_hash, !regs.lighting.disable};
    const Vertex::GpuProgram hw{vs_hash, &glsl, &GenerateGlsl, &config.state, &extra, &setup};
    // No pipeline yet (compiling in the background, or no GLSL): the CPU path draws this one
    const Pipeline* compiled = GetPipeline(&hw);
    if (!compiled) {
        Vertex::g_pipeline_pending = true;
        return false;
    }
    if (HwProgramOnCpu(*compiled, setup, vs_hash))
        return false;
    pipe_scope.reset();

    switch (PrepareHwDraw(d)) {
    case HwPrep::Nothing:
        return true; // nothing to draw
    case HwPrep::TooLarge:
        return false;
    case HwPrep::Draw:
        break;
    }
    const Pipeline* pipeline = BeginDraw(&hw);
    if (!pipeline) {
        Vertex::g_pipeline_pending = true;
        return false;
    }
    // Diagnostic (skinning garble): GPRs and stack CafeGLSL gave each hardware vertex shader
    VertexDebug::LogShaderResources(pipeline->program.vertex, setup);
    debug_draws++;
    g_count.draws++;
    (pipeline->direct ? Vertex::g_stats.direct_draws : Vertex::g_stats.glsl_draws)++;
    g_count.vertices += regs.pipeline.num_vertices;
    g_count.gathered += d.use_gather ? 1 : 0;
    WiiUPerf::Scope vtx_scope(WiiUPerf::Sub::Gx2Vtx);
    if (g_opt.dump_vertex_glsl)
        VertexDebug::LogInputs(regs, setup, d.source_attr); // HWVSIN (glsldump=1)
    {
        WiiUPerf::Scope copy_scope(WiiUPerf::Sub::Gx2VtxCopy);
        BindVertexArrays(d, *pipeline);
    }
    {
        WiiUPerf::Scope fetch_scope(WiiUPerf::Sub::Gx2VtxFetch);
        BindDefaultAttributes(d, *pipeline);
        BindFetchShader(d);
    }
    UploadPicaUniforms(*pipeline);
    if (g_opt.debug_program) [[unlikely]]
        LogProgramDraw(d);

    IssueHwDraw(d);
    runtime.MarkBusy();
    if (WiiUMeas::g_repeat) [[unlikely]]
        DrawCounters::AfterDraw(regs, setup, d.rep_data, d.index_source,
                                d.count * (d.index_u16 ? 2 : 1));
    if (hw_debug_sync)
        runtime.WaitIdle();
    Vertex::LogSummaryEvery2s(fetch_shaders.size());
    return true;
}

inline RasterizerGX2::HwPrep RasterizerGX2::PrepareHwDraw(HwDraw& d) {
    if (!ReadDrawRange(d))
        return HwPrep::Nothing;
    PlanCopies(d);
    return CheckCopySize(d);
}

inline bool RasterizerGX2::ReadDrawRange(HwDraw& d) {
    // The vertex range, the vertex count and the guest's indices (false: nothing to draw)
    const auto info = AnalyzeVertexArray(d.is_indexed);
    if (info.Invalid())
        return false;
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
    return true;
}

inline RasterizerGX2::HwPrep RasterizerGX2::CheckCopySize(const HwDraw& d) {
    const u64 input_size = static_cast<u64>(d.input_size) * d.copied / d.vertex_count;
    // Draws spanning over 1 MB stay on the CPU. (Before the big-endian index fix in
    // AnalyzeVertexArray, MK7's and NSMB2's skinned models looked like this; their real spans are
    // small.) Counted, not logged per draw
    if (input_size > STREAM_BUFFER_SIZE / 8 || d.input_size > STREAM_BUFFER_SIZE / 8) {
        g_count.too_large++;
        return HwPrep::TooLarge;
    }
    return HwPrep::Draw;
}

inline void RasterizerGX2::UploadPicaUniforms(const Pipeline& pipeline) {
    // PICA uniforms (bools, integers, 96 float4s), little-endian words for GX2
    if (pipeline.vs_pica_block < 0)
        return;
    WiiUPerf::Scope uni_scope(WiiUPerf::Sub::Gx2VtxUni);
    auto& setup = pica.vs_setup;
    // Unchanged since the last block (ShaderSetup::uniforms_dirty): reuse it without converting the
    // 96 float4s again (unireuse=0 turns it off, A/B)
    u8* block = (g_opt.uniform_reuse && !setup.uniforms_dirty) || g_exp_uniskip ? pica_block_cache.Reuse(stream)
                                                                               : nullptr;
    if (!block) {
        ConvertPicaUniforms(setup);
        setup.f_dirty = {0, 0};
        block = pica_block_cache.Get(stream, &pica_shadow, sizeof(pica_shadow),
                                     GX2_INVALIDATE_MODE_UNIFORM_BLOCK);
        setup.uniforms_dirty = false;
    }
    GX2SetVertexUniformBlock(pipeline.vs_pica_block, sizeof(VSPicaUniformData), block);
}

inline void RasterizerGX2::ConvertPicaUniforms(const Pica::ShaderSetup& setup) {
    // Only the float uniforms written with a new value since the last block are converted
    // (unidelta=0: all 96)
    auto& uniforms = pica_shadow;
    if (!g_opt.uniform_delta || pica_shadow_owner != &setup) {
        uniforms.SetFromRegs(setup);
        pica_shadow_owner = g_opt.uniform_delta ? &setup : nullptr;
        return;
    }
    uniforms.b = 0;
    for (u32 j = 0; j < setup.uniforms.b.size(); j++)
        uniforms.b |= setup.uniforms.b[j] << j;
    for (u32 j = 0; j < setup.uniforms.i.size(); j++) {
        const auto& value = setup.uniforms.i[j];
        uniforms.i[j] = Common::MakeVec<u32>(value.x, value.y, value.z, value.w);
    }
    for (u32 w = 0; w < 2; w++) {
        for (u64 bits = setup.f_dirty[w]; bits; bits &= bits - 1) {
            const u32 j = w * 64 + std::countr_zero(bits);
            if (j >= setup.uniforms.f.size())
                break;
            const auto& value = setup.uniforms.f[j];
            uniforms.f[j] = Common::MakeVec<f32>(value.x.ToFloat32(), value.y.ToFloat32(),
                                                 value.z.ToFloat32(), value.w.ToFloat32());
        }
    }
}

inline void RasterizerGX2::IssueHwDraw(HwDraw& d) {
    const GX2PrimitiveMode mode = Vertex::PrimitiveMode(regs.pipeline.triangle_topology);
    if (hw_debug_invalidate)
        stream.InvalidateAll();
    if (d.is_indexed && d.placed) {
        DrawIndexedInPlace(d, mode);
    } else if (d.is_indexed) {
        DrawIndexedRebased(d, mode);
    } else if (g_dbg_draw == 1) [[unlikely]] {
        u16* indices = reinterpret_cast<u16*>(stream.Allocate(d.count * 2, GX2_VERTEX_BUFFER_ALIGNMENT));
        for (u32 k = 0; k < d.count; k++)
            indices[k] = static_cast<u16>(k);
        StreamBuffer::Commit(indices, d.count * 2, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
        GX2DrawIndexedEx(mode, d.count, GX2_INDEX_TYPE_U16, indices, 0, 1);
    } else if (g_dbg_draw == 2) [[unlikely]] {
        for (u32 k = 0; k < d.count; k += 24)
            GX2DrawEx(mode, std::min(d.count - k, 24u), k, 1);
    } else if (g_dbg_draw == 3) [[unlikely]] {
        runtime.WaitIdle(TextureRuntime::WaitRelease);
        GX2DrawEx(mode, d.count, 0, 1);
    } else {
        WiiUPerf::Scope draw_scope(WiiUPerf::Sub::Gx2Draw);
        GX2DrawEx(mode, d.count, 0, 1);
    }
}

inline void RasterizerGX2::DrawIndexedInPlace(HwDraw& d, GX2PrimitiveMode mode) {
    // I4: arrays bound at vertex 0, so the guest's indices are used as they are
    std::optional<WiiUPerf::Scope> idx_scope;
    idx_scope.emplace(WiiUPerf::Sub::Gx2VtxIdx);
    const PAddr index_addr = d.base_address + regs.pipeline.index_array.offset;
    const u32 count = d.count;
    if (d.index_u16 && g_opt.vip_idx_in_place && (reinterpret_cast<uintptr_t>(d.index_source) & 1) == 0 &&
        GpuMayReadLate(index_addr, count * 2)) {
        // little-endian u16 read in place (k5p u16le; console exact, Cemu draws nothing)
        g_count.vip_idx_placed++;
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, const_cast<u8*>(d.index_source), count * 2);
        idx_scope.reset();
        WiiUPerf::Scope draw_scope(WiiUPerf::Sub::Gx2Draw);
        memory.GuardInPlace(index_addr, count * 2);
        GX2DrawIndexedEx(mode, count, GX2_INDEX_TYPE_U16_LE, d.index_source, 0, 1);
        return;
    }
    // copied as host u16 (swapped or widened), no rebase
    const u32 size = count * 2;
    if (VCache::g_index && d.index_source) [[unlikely]] {
        const u32 source_size = count * (d.index_u16 ? 2 : 1);
        const VCache::Key key{index_addr, source_size, d.index_u16 ? 2u : 1u, VCache::kIndexHost, 0};
        if (const void* kept = CachedIndices(key, d.index_source, size, [&](u8* out) {
                InPlace::HostIndices(reinterpret_cast<u16*>(out), d.index_source, count, d.index_u16);
            })) {
            idx_scope.reset();
            WiiUPerf::Scope draw_scope(WiiUPerf::Sub::Gx2Draw);
            GX2DrawIndexedEx(mode, count, GX2_INDEX_TYPE_U16, kept, 0, 1);
            return;
        }
    }
    u16* indices = reinterpret_cast<u16*>(stream.Allocate(size, GX2_VERTEX_BUFFER_ALIGNMENT));
    ZeroStreamLines(indices, size);
    InPlace::HostIndices(indices, d.index_source, count, d.index_u16);
    StreamBuffer::Commit(indices, size, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
    WiiUMeas::IndexBytes(size);
    idx_scope.reset();
    WiiUPerf::Scope draw_scope(WiiUPerf::Sub::Gx2Draw);
    GX2DrawIndexedEx(mode, count, GX2_INDEX_TYPE_U16, indices, 0, 1);
}

inline void RasterizerGX2::DrawIndexedRebased(HwDraw& d, GX2PrimitiveMode mode) {
    // Indices rebased to the first copied vertex (or the gathered ones' new numbers); 16-bit
    // unless the copied vertices need 32
    std::optional<WiiUPerf::Scope> idx_scope;
    idx_scope.emplace(WiiUPerf::Sub::Gx2VtxIdx);
    const u8* source = d.index_source;
    const u32 min = d.index_min;
    const u32 count = d.count;
    const std::vector<u32>& compact = GatherCompact();
    const bool wide = d.copied > 0xFFFF;
    const u32 size = count * (wide ? 4 : 2);
    const GX2IndexType type = wide ? GX2_INDEX_TYPE_U32 : GX2_INDEX_TYPE_U16;
    if (VCache::g_index && !d.use_gather && source) [[unlikely]] {
        // the rebased indices are made from the guest indices and min alone (both in the key)
        const PAddr index_addr = d.base_address + regs.pipeline.index_array.offset;
        const VCache::Key key{index_addr, count * (d.index_u16 ? 2 : 1), d.index_u16 ? 2u : 1u,
                              wide ? VCache::kIndexRebased32 : VCache::kIndexRebased16, min};
        if (const void* kept = CachedIndices(key, source, size, [&](u8* out) {
                InPlace::RebasedIndices(out, source, count, d.index_u16, min, wide, nullptr);
            })) {
            idx_scope.reset();
            WiiUPerf::Scope draw_scope(WiiUPerf::Sub::Gx2Draw);
            GX2DrawIndexedEx(mode, count, type, kept, 0, 1);
            return;
        }
    }
    u8* indices = stream.Allocate(size, GX2_VERTEX_BUFFER_ALIGNMENT);
    ZeroStreamLines(indices, size);
    InPlace::RebasedIndices(indices, source, count, d.index_u16, min, wide, d.use_gather ? compact.data() : nullptr);
    StreamBuffer::Commit(indices, size, GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER);
    WiiUMeas::IndexBytes(size);
    idx_scope.reset();
    WiiUPerf::Scope draw_scope(WiiUPerf::Sub::Gx2Draw);
    GX2DrawIndexedEx(mode, count, type, indices, 0, 1);
}

namespace {
struct VsDbgContext {
    Memory::MemorySystem* memory;
    PAddr loader0; // base address + loader 0's data offset
    u32 byte_count;
};
const u8* VsDbgVertex(const void* ctx, u32 index) {
    const auto& c = *static_cast<const VsDbgContext*>(ctx);
    return c.memory->GetPhysicalPointer(c.loader0 + index * c.byte_count);
}
} // namespace

void RasterizerGX2::LogProgramDraw(const HwDraw& d) {
    const auto& loader = regs.pipeline.vertex_attributes.attribute_loaders[0];
    const VsDbgContext ctx{&memory, d.base_address + loader.data_offset, loader.byte_count};
    const VertexDebug::DrawInfo info{d.count,      d.is_indexed,   d.index_min, d.index_max,
                                     d.use_gather, d.index_u16,    d.index_source,
                                     &VsDbgVertex, &ctx,           loader.byte_count};
    VertexDebug::LogProgramDraw(pica.vs_setup, g_opt.debug_program, g_opt.debug_program_b0, info);
}

void Vertex::LogSummaryEvery2s(std::size_t fetch_shaders) {
    static OSTime last = OSGetSystemTime();
    if (OSTicksToMilliseconds(OSGetSystemTime() - last) < 2000)
        return;
    auto& c = g_count;
    LOG_INFO(Render,
             "HWVS draws={} vertices={} fallbacks={} (compiling {}, too large {}, deep stack {}, nested index {}, pred site {}) gathered={} "
             "fetch shaders={} in-place arrays={} repacked={} ({} bytes); CPU draws: pica {} ({} verts), gs {}, lighting {}, shadow {}, depthpair {}",
             c.draws, c.vertices, c.fallbacks, c.pending, c.too_large, c.addr_cpu, c.nest_cpu, c.pred_cpu, c.gathered,
             fetch_shaders, c.inplace_arrays, c.repacked_arrays, c.repacked_bytes, Pica::not_accelerated,
             Pica::not_accelerated_vertices, c.cpu_gs, c.cpu_lighting, c.cpu_shadow, c.pair_cpu);
    c.draws = c.vertices = c.fallbacks = c.pending = c.too_large = c.gathered = c.addr_cpu = c.nest_cpu = c.pred_cpu = 0;
    LogGsCounts(); // HWVS gs (gs_draw.cpp)
    if (Pica::ShadowSkip::g_on) {
        auto& s = Pica::ShadowSkip::g_count;
        LOG_INFO(Render, "HWVS shadowskip dropped={} ({} verts) kept={}", s.dropped, s.dropped_vertices,
                 s.kept);
        s = {};
    }
    {
        const auto& r = Pica::cpu_draw_reason;
        const auto& t = Pica::cpu_draw_topology;
        if (Pica::not_accelerated)
            LOG_INFO(Render, "HWVS CPU draw reasons: gs {} hwshader-off {} assembler-not-empty {} list-count {} other {}; topology list {} strip {} fan {} shader {}",
                     r[1], r[2], r[3], r[4], r[0], t[0], t[1], t[2], t[3]);
        for (auto& v : Pica::cpu_draw_reason)
            v = 0;
        for (auto& v : Pica::cpu_draw_topology)
            v = 0;
    }
    Pica::not_accelerated = Pica::not_accelerated_vertices = 0;
    c.cpu_gs = c.cpu_lighting = c.cpu_shadow = c.pair_cpu = 0;
    c.inplace_arrays = c.repacked_arrays = c.repacked_bytes = 0;
    if (g_opt.vip_on)
        LOG_INFO(Render, "VTXIP draws={} fallbacks={} idx_in_place={} gathers_saved={}", c.vip_draws,
                 c.vip_fallbacks, c.vip_idx_placed, c.vip_gather_saved);
    c.vip_draws = c.vip_fallbacks = c.vip_idx_placed = c.vip_gather_saved = 0;
    if constexpr (Vertex::kLogCounts) {
        if (g_opt.word_fetch)
            LOG_INFO(Render, "VTXWF plans={} streams={}", c.word_arrays, c.word_streams);
        c.word_arrays = c.word_streams = 0;
    }
    if (Census::g_copies || Census::g_waits) {
        static u32 census_last_frame = 0;
        const u32 now = Census::g_frames.load(std::memory_order_relaxed);
        const u32 frames = now - census_last_frame;
        census_last_frame = now;
        if (Census::g_copies) {
            LOG_INFO(Render, "{} reuse_entries={}", Census::g_copy_window.Line(frames), Census::g_reuse.Size());
            Census::g_copy_window = {};
        }
        if (Census::g_waits) {
            LOG_INFO(Render, "{}", Census::g_wait_window.Line(frames));
            Census::g_wait_window = {};
        }
    }
    if (VCache::g_on) {
        auto& vc = VCache::Instance();
        const auto& s = vc.stats;
        LOG_INFO(Render,
                 "VCACHE hits={} ({}KB) new={} changed={} ({}KB) dynamic={} full={} evicted={} "
                 "not_offered gather={} repack={} | entries={} live={}KB pending={}KB",
                 s.hits, s.hit_bytes >> 10, s.writes_new, s.writes_changed, s.write_bytes >> 10,
                 s.bypass_dynamic, s.bypass_full, s.evictions, s.skip_gather, s.skip_repack, vc.Entries(),
                 vc.LiveBytes() >> 10, vc.PendingBytes() >> 10);
        vc.stats = {};
    }
    if (VCache::g_index) {
        // vcacheidx: index buffers (entries / live / pending / evicted are shared with VCACHE)
        auto& vc = VCache::Instance();
        const auto& s = vc.index_stats;
        LOG_INFO(Render,
                 "VCACHEIDX hits={} ({}KB) new={} changed={} ({}KB) dynamic={} full={} | entries={} live={}KB "
                 "pending={}KB",
                 s.hits, s.hit_bytes >> 10, s.writes_new, s.writes_changed, s.write_bytes >> 10,
                 s.bypass_dynamic, s.bypass_full, vc.Entries(), vc.LiveBytes() >> 10, vc.PendingBytes() >> 10);
        vc.index_stats = {};
    }
    LutRingLog();
    last = OSGetSystemTime();
}

} // namespace GX2
