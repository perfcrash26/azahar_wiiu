// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Pipelines: a PICA fragment configuration (and, for GPU vertex shaders, the PICA vertex shader)
// to a compiled GX2 program, with a memo that skips the lookup while the registers it reads
// don't change (pipememo)

#include <cstdio>
#include <cstring>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include "common/hash.h"
#include "common/logging/log.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_gx2/pixel/async_compile.h"
#include "video_core/renderer_gx2/core/rasterizer.h"
#include "video_core/renderer_gx2/pixel/pixel_shaders.h"
#include "video_core/renderer_gx2/pixel/shared_shaders.h"
#include "video_core/renderer_gx2/pixel/standin.h"
#include "video_core/renderer_gx2/pixel/standin_ps.h"
#include "video_core/renderer_gx2/vertex/vertex_path.h"
#include "video_core/wiiu_meas.h"
#include "video_core/shader/generator/glsl_fs_shader_gen.h"
#include "video_core/shader/generator/glsl_shader_gen.h"

namespace GX2 {

namespace {
bool pipe_memo = false;     // pipememo=1 (W9)
bool pipe_dirty = false;    // pipedirty=1: PicaCore::fs_memo_dirty instead of comparing the registers
} // namespace

void SetPipelineMemo(bool on) {
    pipe_memo = on;
}

void SetPipelineDirty(bool on) {
    pipe_dirty = on;
}

std::span<const VertexAttrib> RasterizerGX2::PipelineAttribs() {
    static constexpr VertexAttrib attribs[] = {
        {"vert_position", offsetof(HardwareVertex, position), 4},
        {"vert_color", offsetof(HardwareVertex, color), 4},
        {"vert_texcoord0", offsetof(HardwareVertex, tex_coord0), 2},
        {"vert_texcoord1", offsetof(HardwareVertex, tex_coord1), 2},
        {"vert_texcoord2", offsetof(HardwareVertex, tex_coord2), 2},
        {"vert_texcoord0_w", offsetof(HardwareVertex, tex_coord0_w), 1},
        {"vert_normquat", offsetof(HardwareVertex, normquat), 4},
        {"vert_view", offsetof(HardwareVertex, view), 3},
    };
    return attribs;
}

void RasterizerGX2::FindPipelineLocations(Pipeline& pipeline) {
    const auto& program = pipeline.program;
    pipeline.vs_block = UniformBlockLocation(program.vertex, "vs_data");
    pipeline.vs_pica_block = UniformBlockLocation(program.vertex, "vs_pica_data");
    pipeline.fs_block = UniformBlockLocation(program.pixel, "fs_data");
    // A block larger than what we upload makes the GPU read past it: stale or uninitialised memory
    static int size_warnings = 0;
    const auto check_size = [](const auto* shader, const char* name, std::size_t uploaded) {
        for (u32 i = 0; shader && i < shader->uniformBlockCount; i++) {
            if (std::strcmp(shader->uniformBlocks[i].name, name) == 0 &&
                shader->uniformBlocks[i].size > uploaded && size_warnings++ < 8) {
                LOG_WARNING(Render, "GX2: uniform block {} is {} bytes, we upload {}", name,
                            shader->uniformBlocks[i].size, uploaded);
            }
        }
    };
    check_size(program.vertex, "vs_data", sizeof(vs_data));
    check_size(program.vertex, "vs_pica_data", sizeof(Pica::Shader::Generator::VSPicaUniformData));
    check_size(program.pixel, "fs_data", sizeof(fs_data));
    static constexpr const char* texture_names[] = {"tex0", "tex1", "tex2"};
    static constexpr const char* lut_names[] = {"texture_buffer_lut_lf", "texture_buffer_lut_rg",
                                                "texture_buffer_lut_rgba"};
    for (u32 i = 0; i < 3; i++) {
        pipeline.textures[i] = SamplerLocation(program.pixel, texture_names[i]);
        pipeline.luts[i] = SamplerLocation(program.pixel, lut_names[i]);
    }
}

// gx2_psshare: a pipeline whose shaders are asked for per stage and not bound yet. Builds it once
// both are ready; until then a general pixel shader (gx2_standin) or nothing
const RasterizerGX2::Pipeline* RasterizerGX2::PendingPipeline(Pipeline& pipeline,
                                                              const Pica::Shader::FSConfig& config) {
    using SharedShaders::State;
    GX2VertexShader* vertex = pipeline.direct;
    GX2PixelShader* pixel = nullptr;
    const State vs =
        vertex ? State::Ready : SharedShaders::FindVertex(pipeline.vs_key, &vertex);
    const State ps = SharedShaders::FindPixel(pipeline.ps_key, &pixel);
    const auto build = [&](Pipeline& out, GX2PixelShader* shader) {
        out.program.vertex = vertex;
        out.program.pixel = shader;
        out.program.shared_vertex = out.program.shared_pixel = true;
        FinishProgram(out.program, PipelineAttribs());
        FindPipelineLocations(out);
    };
    // gx2_standin=3 (diag): the general shader for every configuration it covers, to compare pictures
    const bool force = Standin::g_standin >= 3 && !Standin::Unsupported(config);
    if (vs == State::Ready && ps == State::Ready && !force) {
        build(pipeline, pixel);
        return &pipeline;
    }
    if (Standin::g_rt_wait && !force && (vs == State::Pending || ps == State::Pending) &&
        TargetSampled()) {
        // gx2_standin_rt: another pass reads this target as a texture: wait for the real shaders
        const OSTime start = OSGetSystemTime();
        State v = vs, p = ps;
        while ((v == State::Pending || p == State::Pending) &&
               OSTicksToMilliseconds(OSGetSystemTime() - start) < 5000) {
            OSSleepTicks(OSMicrosecondsToTicks(250));
            if (v == State::Pending)
                v = SharedShaders::FindVertex(pipeline.vs_key, &vertex);
            if (p == State::Pending)
                p = SharedShaders::FindPixel(pipeline.ps_key, &pixel);
        }
        rt_waits++;
        if ((rt_waits & (rt_waits - 1)) == 0) // 1, 2, 4, ...
            LOG_INFO(Render, "RTWAIT {} draws waited for their shaders (target {:08x} / {:08x} is read as "
                             "a texture), this one {:.1f} ms",
                     rt_waits, draw_color, draw_depth,
                     OSTicksToMicroseconds(OSGetSystemTime() - start) / 1000.0);
        if (v == State::Ready && p == State::Ready) {
            build(pipeline, pixel);
            return &pipeline;
        }
        pending = v == State::Ready ? Pending::Pixel : Pending::Vertex;
        return nullptr;
    }
    pending = vs == State::Ready ? Pending::Pixel : Pending::Vertex;
    if (vs != State::Ready || (ps != State::Pending && !force) || !Standin::g_standin)
        return nullptr;
    if (Standin::Unsupported(config)) {
        pending = Pending::NotCovered;
        return nullptr;
    }
    const int variant = Standin::Pick(config);
    Pipeline& standin =
        standin_pipelines[Common::HashCombine(pipeline.vs_key, static_cast<u64>(variant))];
    if (!standin.program) {
        build(standin, Standin::PixelShader(variant));
        standin.hash = pipeline.hash;
        standin.direct = pipeline.direct;
        standin.standin_block = UniformBlockLocation(standin.program.pixel, "kub_cfg");
    }
    standin_config = config;
    return &standin;
}

const RasterizerGX2::Pipeline* RasterizerGX2::GetPipeline(const Vertex::GpuProgram* hw) {
    pending = Pending::None;
    if (AsyncCompile::Enabled())
        CollectAsyncPrograms();
    if (const Pipeline* memo = MemoPipeline(hw))
        return memo;
    memo_pipeline = nullptr;
    const Pica::Shader::FSConfig config{regs};
    // Hardware vertex shader pipelines (P2) pair the fragment shader with a PICA vertex shader
    const std::size_t hash = hw ? Common::HashCombine(config.Hash(), hw->hash) : config.Hash();
    if (const auto it = pipelines.find(hash); it != pipelines.end())
        return KnownPipeline(it->second, config, hw);
    // The vertex stage: CPU pass-through, direct GX2 microcode or GLSL (vertex/vertex_path.h)
    const Vertex::Stage vs_stage = Vertex::Prepare(hw);
    if (vs_stage.why == Vertex::Fallback::NoGlsl) {
        LOG_WARNING(Render, "GX2: no GLSL for PICA vertex shader {:016x}", hw->hash);
        pipelines.emplace(hash, Pipeline{});
        return nullptr;
    }
    // The pixel stage (pixel/pixel_shaders.h)
    const std::string fragment_source = PixelShaders::Source(config, user_config, hash);
    PixelShaders::DumpSources(hash, vs_stage.glsl, fragment_source);
    const OSTime start = OSGetSystemTime();
    if (SharedShaders::g_stats.pipelines++ == 0)
        SharedShaders::g_stats.first_ms = OSTicksToMilliseconds(OSGetSystemTime());
    if (SharedShaders::g_on)
        return NewSharedPipeline(hash, hw, vs_stage, fragment_source, config, start);
    if (AsyncCompile::Enabled())
        return NewAsyncPipeline(hash, vs_stage.glsl, fragment_source);
    return NewCompiledPipeline(hash, vs_stage.glsl, fragment_source, start);
}

// gx2_async: programs compiled on core 0 since the last lookup go into their pipelines
inline void RasterizerGX2::CollectAsyncPrograms() {
    for (auto& done : AsyncCompile::Collect()) {
        const auto it = pipelines.find(done.key);
        if (!done.program) {
            LOG_ERROR(Render, "GX2: fragment shader {:016x} failed to compile: {}", done.key,
                      done.log);
            continue;
        }
        if (it == pipelines.end())
            continue;
        FinishProgram(done.program, PipelineAttribs());
        it->second.program = done.program;
        FindPipelineLocations(it->second);
    }
}

// pipememo: the last pipeline while the registers it reads and the vertex shader are unchanged
inline const RasterizerGX2::Pipeline* RasterizerGX2::MemoPipeline(const Vertex::GpuProgram* hw) {
    // Same fragment registers and vertex shader as the last lookup: the same pipeline (pipelines
    // is never pruned, so the pointer stays valid; FSConfig reads only registers 0x40-0x1FF). The
    // LUT index/data ports (proctex 0xAF-0xB7, fog 0xE6-0xEF, lighting 0x1C5-0x1CF) change with
    // every table upload and feed no config, so they are left out
    // (PicaCore::FsMemoRanges: also without the texture units' size, address, LOD and format)
    static constexpr auto& memo_ranges = Pica::PicaCore::FsMemoRanges;
    const auto memo_same = [this] {
        for (const auto& [lo, hi] : memo_ranges)
            if (std::memcmp(&memo_regs[lo - 0x40], &regs.reg_array[lo], (hi - lo) * 4) != 0)
                return false;
        return true;
    };
    const u64 hw_key = hw ? hw->hash : 0;
    const bool memo_valid = pipe_memo && memo_pipeline && memo_hw == hw_key &&
                            memo_has_hw == (hw != nullptr) && memo_pipeline->program;
    if (memo_valid && pipe_dirty && !pica.fs_memo_dirty) {
        // meas: the flag must never say "unchanged" while the registers differ
        if (WiiUMeas::g_on) {
            WiiUMeas::g_memo_hit++;
            if (!memo_same())
                WiiUMeas::g_memo_flag_wrong++;
        }
        return memo_pipeline;
    }
    if (memo_valid && !pipe_dirty && memo_same()) {
        if (WiiUMeas::g_on)
            WiiUMeas::g_memo_hit++;
        return memo_pipeline;
    }
    if (WiiUMeas::g_on && pipe_memo && memo_pipeline) {
        // meas: the first register that differed (0 = another vertex shader)
        u32 first = 0;
        if (memo_hw == hw_key && memo_has_hw == (hw != nullptr)) {
            for (const auto& [lo, hi] : memo_ranges) {
                for (u32 r = lo; r < hi && !first; r++)
                    if (memo_regs[r - 0x40] != regs.reg_array[r])
                        first = r;
                if (first)
                    break;
            }
        }
        WiiUMeas::g_memo_miss++;
        WiiUMeas::g_memo_reg[first]++;
    }
    return nullptr;
}

// A pipeline seen before: ready, pending its shaders (stand-in or skip) or failed
inline const RasterizerGX2::Pipeline* RasterizerGX2::KnownPipeline(Pipeline& pipeline,
                                                            const Pica::Shader::FSConfig& config,
                                                            const Vertex::GpuProgram* hw) {
    const u64 hw_key = hw ? hw->hash : 0;
    if (pipe_memo && pipeline.program) {
        std::memcpy(memo_regs.data(), &regs.reg_array[0x40], sizeof(memo_regs));
        pica.fs_memo_dirty = false;
        memo_hw = hw_key;
        memo_has_hw = hw != nullptr;
        memo_pipeline = &pipeline;
    }
    if (pipeline.program)
        return &pipeline;
    if (pipeline.vs_key)
        return PendingPipeline(pipeline, config);
    pending = Pending::Pixel;
    return nullptr;
}

// gx2_psshare: the stages asked for one by one (shared between pipelines); ready, stand-in or skip
const RasterizerGX2::Pipeline* RasterizerGX2::NewSharedPipeline(std::size_t hash,
                                                                const Vertex::GpuProgram* hw,
                                                                const Vertex::Stage& vs_stage,
                                                                const std::string& fragment_source,
                                                                const Pica::Shader::FSConfig& config,
                                                                OSTime start) {
    GX2VertexShader* const direct = vs_stage.shader;
    const std::string& vs_source = vs_stage.glsl;
    Pipeline pipeline;
    const bool async = AsyncCompile::Enabled();
    pipeline.hash = hash;
    pipeline.direct = direct;
    pipeline.vs_key = direct ? hw->hash : SharedShaders::Key(vs_source);
    pipeline.ps_key = SharedShaders::Key(fragment_source);
    GX2VertexShader* vertex = direct;
    GX2PixelShader* pixel;
    if (!direct)
        SharedShaders::GetVertex(vs_source, pipeline.vs_key, async && hw, &vertex);
    SharedShaders::GetPixel(fragment_source, pipeline.ps_key, async, &pixel);
    LOG_INFO(Render, "GX2: pipeline {:016x} vs {:016x} ps {:016x} in {:.1f} ms ({} pipelines)", hash,
             pipeline.vs_key, pipeline.ps_key,
             OSTicksToMicroseconds(OSGetSystemTime() - start) / 1000.0, pipelines.size() + 1);
    return PendingPipeline(pipelines.emplace(hash, std::move(pipeline)).first->second, config);
}

// gx2_async without gx2_psshare: cached programs load at once, new ones compile on core 0
const RasterizerGX2::Pipeline* RasterizerGX2::NewAsyncPipeline(std::size_t hash,
                                                               const std::string& vs_source,
                                                               const std::string& fragment_source) {
    Pipeline pipeline;
    // Cached shaders load at once; new ones compile on core 0 and their draws are skipped
    const bool loaded = LoadCachedShaders(vs_source, fragment_source, pipeline.program);
    if (!loaded) {
        AsyncCompile::Submit(hash, vs_source, fragment_source);
        pipelines.emplace(hash, Pipeline{});
        pending = Pending::Pixel;
        return nullptr;
    }
    FinishProgram(pipeline.program, PipelineAttribs());
    FindPipelineLocations(pipeline);
    pipeline.hash = hash;
    return &pipelines.emplace(hash, std::move(pipeline)).first->second;
}

// Neither: the program compiles (or loads from the shader cache) now
const RasterizerGX2::Pipeline* RasterizerGX2::NewCompiledPipeline(std::size_t hash,
                                                                  const std::string& vs_source,
                                                                  const std::string& fragment_source,
                                                                  OSTime start) {
    std::string log;
    Pipeline pipeline;
    pipeline.program = CompileProgram(vs_source, fragment_source, PipelineAttribs(), log);
    const double ms = OSTicksToMicroseconds(OSGetSystemTime() - start) / 1000.0;
    if (!pipeline.program) {
        LOG_ERROR(Render, "GX2: fragment shader {:016x} failed to compile: {}", hash, log);
        pipelines.emplace(hash, std::move(pipeline));
        return nullptr;
    }
    LOG_INFO(Render, "GX2: compiled fragment shader {:016x} in {:.1f} ms ({} pipelines)", hash, ms,
             pipelines.size() + 1);

    FindPipelineLocations(pipeline);
    pipeline.hash = hash;
    return &pipelines.emplace(hash, std::move(pipeline)).first->second;
}

} // namespace GX2
