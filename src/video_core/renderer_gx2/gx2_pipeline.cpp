// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Pipelines: a PICA fragment configuration (and, for GPU vertex shaders, the PICA vertex shader)
// to a compiled GX2 program, with a memo that skips the lookup while the registers it reads
// don't change (pipememo)

#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <coreinit/time.h>
#include "common/hash.h"
#include "common/logging/log.h"
#include "common/wiiu_home.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_gx2/gx2_async_compile.h"
#include "video_core/renderer_gx2/gx2_rasterizer.h"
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

const RasterizerGX2::Pipeline* RasterizerGX2::GetPipeline(const HwVertexShader* hw) {
    if (AsyncCompile::Enabled()) {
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
    memo_pipeline = nullptr;
    const Pica::Shader::FSConfig config{regs};
    // Hardware vertex shader pipelines (P2) pair the fragment shader with a PICA vertex shader
    const std::size_t hash = hw ? Common::HashCombine(config.Hash(), hw->hash) : config.Hash();
    if (const auto it = pipelines.find(hash); it != pipelines.end()) {
        if (pipe_memo && it->second.program) {
            std::memcpy(memo_regs.data(), &regs.reg_array[0x40], sizeof(memo_regs));
            pica.fs_memo_dirty = false;
            memo_hw = hw_key;
            memo_has_hw = hw != nullptr;
            memo_pipeline = &it->second;
        }
        return it->second.program ? &it->second : nullptr;
    }
    std::string hw_vertex_source;
    if (hw) {
        hw_vertex_source = hw->generate();
        if (hw_vertex_source.empty()) {
            LOG_WARNING(Render, "GX2: no GLSL for PICA vertex shader {:016x}", hw->hash);
            pipelines.emplace(hash, Pipeline{});
            return nullptr;
        }
    }
    const std::string& vs_source = hw ? hw_vertex_source : vertex_source;


    std::string fragment_source =
        std::string{GLSL_PREAMBLE} +
        Pica::Shader::Generator::GLSL::GenerateFragmentShader(config, user_config,
                                                              ShaderProfile());
    if (DebugMask() & (1024 | 8192 | 16384)) {
        // Plain texture() instead of textureLod with a computed LOD
        const auto start = fragment_source.find("vec4 sampleTexUnit0() {\n");
        if (start != std::string::npos) {
            const auto body = start + 24;
            const auto end = fragment_source.find('\n', body);
            const char* replacement =
                (DebugMask() & 8192)    ? "return textureLod(tex0, texcoord0, 0.0);"
                : (DebugMask() & 16384) ? "return textureLod(tex0, texcoord0, getLod(texcoord0 * "
                                          "vec2(textureSize(tex0, 0))));"
                                        : "return texture(tex0, texcoord0);";
            fragment_source.replace(body, end - body, replacement);
        }
    }
    if (DebugMask() & 2048) {
        // Show textureSize(tex0) / 256 as colour
        const auto end = fragment_source.rfind('}');
        fragment_source.insert(end, "color = vec4(vec2(textureSize(tex0, 0)) / 256.0, 0.5, 1.0);\n");
    }
    if (DebugMask() & 512) {
        // Show texture unit 0 as opaque colour
        const auto end = fragment_source.rfind('}');
        fragment_source.insert(end, "color = vec4(sampleTexUnit0().rgb, 1.0);\n");
    }
    if ((DebugMask() & 256) ||
        std::find(g_red_pipes.begin(), g_red_pipes.end(), static_cast<u64>(hash)) != g_red_pipes.end()) {
        // Force a solid colour: shows whether geometry rasterizes at all (redpipe=<hex>,...: those only)
        const auto end = fragment_source.rfind('}');
        fragment_source.insert(end, g_pipe_out == 1   ? "color = vec4(sampleTexUnit0().rgb, 1.0);\n"
                                   : g_pipe_out == 2 ? "color = vec4(primary_color.rgb, 1.0);\n"
                                   : g_pipe_out == 3 ? "color = vec4(primary_fragment_color.rgb, 1.0);\n"
                                   : g_pipe_out == 4 ? "color = vec4(vec3(combiner_output.a), 1.0);\n"
                                   : g_pipe_out == 5 ? "color = vec4(sampleTexUnit0().aaa, 1.0);\n"
                                                     : "color = vec4(1.0, 0.0, 0.0, 1.0);\n");
    }
    if (DebugMask() & 48) {
        const auto pos = fragment_source.find("gl_FragDepth = depth;");
        if (pos != std::string::npos) {
            fragment_source.replace(pos, 21, (DebugMask() & 16) ? "" : "gl_FragDepth = 0.5;");
        }
    }
    // A "shaderdump" file (content or the SD folder) writes each new pipeline's sources to
    // <SD folder>/shaders/<hash>.{vert,frag}, to compile them on the PC
    static const bool dump = [] {
        for (const std::string path : {std::string("fs:/vol/content/shaderdump"), Common::WiiUHome("shaderdump")})
            if (FILE* f = std::fopen(path.c_str(), "r")) {
                std::fclose(f);
                mkdir(Common::WiiUHome("shaders").c_str(), 0777);
                return true;
            }
        return false;
    }();
    if (dump) {
        for (const auto& [ext, text] : std::initializer_list<std::pair<const char*, const std::string*>>{{"vert", &vs_source}, {"frag", &fragment_source}}) {
            const std::string path = fmt::format("{}shaders/{:016x}.{}", WiiUHomeDir(), hash, ext);
            if (FILE* f = std::fopen(path.c_str(), "w")) {
                std::fwrite(text->data(), 1, text->size(), f);
                std::fclose(f);
            }
        }
    }
    std::string log;
    const OSTime start = OSGetSystemTime();
    Pipeline pipeline;
    if (AsyncCompile::Enabled()) {
        // Cached shaders load at once; new ones compile on core 0 and their draws are skipped
        if (!LoadCachedShaders(vs_source, fragment_source, pipeline.program)) {
            AsyncCompile::Submit(hash, vs_source, fragment_source);
            pipelines.emplace(hash, Pipeline{});
            return nullptr;
        }
        FinishProgram(pipeline.program, PipelineAttribs());
        FindPipelineLocations(pipeline);
        pipeline.hash = hash;
        return &pipelines.emplace(hash, std::move(pipeline)).first->second;
    }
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
