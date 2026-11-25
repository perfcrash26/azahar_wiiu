// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstdio>
#include <string>
#include <unordered_set>
#include <cafeglsl/CafeGLSLCompiler.h>
#include <coreinit/time.h>
#include <sys/stat.h>
#include "common/logging/log.h"
#include "video_core/renderer_gx2/gx2_shader_probe.h"
#include "video_core/shader/generator/glsl_fs_shader_gen.h"
#include "video_core/shader/generator/glsl_shader_gen.h"
#include "video_core/shader/generator/profile.h"

namespace GX2 {

namespace {

constexpr const char* PROBE_DIR = "fs:/vol/external01/citra/shaders";

bool Enabled() {
    static const bool enabled = [] {
        struct stat st;
        return stat("fs:/vol/content/shaderprobe", &st) == 0 ||
               stat("fs:/vol/external01/citra/shaderprobe", &st) == 0;
    }();
    return enabled;
}

// What a GX2 backend can offer the generator: GLSL 3.30-level features, no geometry shaders,
// no framebuffer fetch or interlock, no logic op in hardware.
const Pica::Shader::Profile& WiiUProfile() {
    static const Pica::Shader::Profile profile{
        .has_separable_shaders = false,
        .has_clip_planes = false,
        .has_geometry_shader = false,
        .has_custom_border_color = false,
        .has_fragment_shader_interlock = false,
        .has_fragment_shader_barycentric = false,
        .has_blend_minmax_factor = false,
        .has_minus_one_to_one_range = true,
        .has_logic_op = false,
        .is_vulkan = false,
    };
    return profile;
}

void WriteFile(const std::string& path, const std::string& text) {
    if (FILE* file = std::fopen(path.c_str(), "w")) {
        std::fwrite(text.data(), 1, text.size(), file);
        std::fclose(file);
    }
}

} // namespace

void ShaderProbe(const Pica::RegsInternal& regs) {
    if (!Enabled()) {
        return;
    }
    static std::unordered_set<std::size_t> seen;
    static FILE* summary;
    static std::string vertex_source;

    const Pica::Shader::FSConfig config{regs};
    const std::size_t hash = config.Hash();
    if (!seen.insert(hash).second) {
        return;
    }
    if (seen.size() == 1) {
        mkdir("fs:/vol/external01/citra", 0777);
        mkdir(PROBE_DIR, 0777);
        summary = std::fopen("fs:/vol/external01/citra/shaders/summary.txt", "a");
        InitGLSLCompiler();
        vertex_source = "#version 430 core\n" +
                        Pica::Shader::Generator::GLSL::GenerateTrivialVertexShader(false, false);
        WriteFile(std::string{PROBE_DIR} + "/trivial.vert", vertex_source);
    }

    const std::string fragment_source =
        "#version 430 core\n" +
        Pica::Shader::Generator::GLSL::GenerateFragmentShader(config, {}, WiiUProfile());
    const std::string base = fmt::format("{}/{:016x}", PROBE_DIR, hash);
    WriteFile(base + ".frag", fragment_source);

    static char log[8192];
    log[0] = '\0';
    GX2VertexShader* vertex = nullptr;
    GX2PixelShader* pixel = nullptr;
    const OSTime start = OSGetSystemTime();
    const GX2ShaderMode mode =
        CompileShaderPair(vertex_source.c_str(), fragment_source.c_str(), GLSL_COMPILE_BLOCK,
                          &vertex, &pixel, log, sizeof(log), GLSL_COMPILER_FLAG_NONE);
    const double ms = OSTicksToMicroseconds(OSGetSystemTime() - start) / 1000.0;
    const bool ok = mode != GLSL_SHADER_MODE_ERROR;

    const std::string line = fmt::format(
        "SHADERPROBE {:016x} {} {:.1f} ms, {} bytes GLSL, {} bytes GX2 program, {} uniform blocks, "
        "{} samplers{}{}",
        hash, ok ? "PASS" : "FAIL", ms, fragment_source.size(), ok ? pixel->size : 0,
        ok ? pixel->uniformBlockCount : 0, ok ? pixel->samplerVarCount : 0, ok ? "" : ": ",
        ok ? "" : log);
    LOG_INFO(Render, "{}", line);
    if (summary) {
        std::fprintf(summary, "%s\n", line.c_str());
        std::fflush(summary);
    }
    if (!ok) {
        WriteFile(base + ".log", log);
    }
    FreeShaders(vertex, pixel);
}

} // namespace GX2
