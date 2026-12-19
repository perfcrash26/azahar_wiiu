// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#ifdef __WIIU__

#include <cstdio>
#include <unordered_set>
#include <sys/stat.h>
#include "common/logging/log.h"
#include "common/wiiu_home.h"
#include "video_core/pica/regs_internal.h"
#include "video_core/pica/wiiu_shader_dump.h"
#include "video_core/renderer_gx2/core/util.h"
#include "video_core/shader/generator/glsl_fs_shader_gen.h"
#include "video_core/shader/generator/glsl_shader_gen.h"

namespace Pica::WiiUShaderDump {

namespace {
std::string DumpDir() {
    return Common::WiiUHome("shaders/");
}

bool WriteFile(const std::string& path, const void* data, std::size_t size) {
    FILE* file = std::fopen(path.c_str(), "wb");
    if (!file) {
        return false;
    }
    std::fwrite(data, 1, size, file);
    std::fclose(file);
    return true;
}
} // namespace

void OnDraw(const RegsInternal& regs) {
    static const bool enabled = [] {
        struct stat st;
        const bool exists = stat(DumpDir().c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        if (exists) {
            const std::string vs = Shader::Generator::GLSL::GenerateTrivialVertexShader(false, false);
            WriteFile(DumpDir() + "trivial.vert", vs.data(), vs.size());
        }
        return exists;
    }();
    if (!enabled) {
        return;
    }

    static std::unordered_set<std::size_t> seen;
    const Shader::FSConfig config{regs};
    const std::size_t hash = config.Hash();
    if (!seen.insert(hash).second) {
        return;
    }

    const std::string source =
        Shader::Generator::GLSL::GenerateFragmentShader(config, {}, GX2::ShaderProfile());
    char name[64];
    std::snprintf(name, sizeof(name), "%016llx", static_cast<unsigned long long>(hash));
    // the raw config lets a host-side tool regenerate the shader with a different profile
    WriteFile(DumpDir() + name + ".frag", source.data(), source.size());
    WriteFile(DumpDir() + name + ".fsconfig", &config, sizeof(config));
    LOG_INFO(HW_GPU, "WIIU_SHADER_DUMP {} ({} states)", name, seen.size());
}

} // namespace Pica::WiiUShaderDump

#endif
