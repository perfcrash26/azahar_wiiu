// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cstdio>
#include <initializer_list>
#include <utility>
#include <sys/stat.h>
#include <fmt/format.h>
#include "common/wiiu_home.h"
#include "video_core/renderer_gx2/core/rasterizer.h"
#include "video_core/renderer_gx2/core/util.h"
#include "video_core/renderer_gx2/pixel/pixel_shaders.h"

namespace GX2::PixelShaders {

std::string Source(const Pica::Shader::FSConfig& config, const Pica::Shader::UserConfig& user,
                   u64 pipeline_hash) {
    std::string fragment_source =
        std::string{GLSL_PREAMBLE} +
        Pica::Shader::Generator::GLSL::GenerateFragmentShader(config, user, ShaderProfile());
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
        std::find(g_red_pipes.begin(), g_red_pipes.end(), pipeline_hash) != g_red_pipes.end()) {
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
    return fragment_source;
}

void DumpSources(u64 pipeline_hash, const std::string& vs_source, const std::string& fs_source) {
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
        for (const auto& [ext, text] : std::initializer_list<std::pair<const char*, const std::string*>>{{"vert", &vs_source}, {"frag", &fs_source}}) {
            const std::string path = fmt::format("{}shaders/{:016x}.{}", WiiUHomeDir(), pipeline_hash, ext);
            if (FILE* f = std::fopen(path.c_str(), "w")) {
                std::fwrite(text->data(), 1, text->size(), f);
                std::fclose(f);
            }
        }
    }
}

} // namespace GX2::PixelShaders
