// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <string>
#include <gx2/shaders.h>
#include "common/common_types.h"

namespace Pica {
struct ShaderSetup;
}
namespace Pica::Shader::Generator {
struct ExtraVSConfig;
struct PicaVSConfigState;
} // namespace Pica::Shader::Generator

// vspath=gx2 (gx2_vsdirect, default on): PICA vertex programs go straight to GX2 microcode
// (r700/picavs.h), on the calling thread in a few ms, instead of through GLSL and CafeGLSL. What it
// doesn't cover takes the GLSL path. The choice is made once per vertex shader configuration and
// kept, so all passes of a model are shaded alike (depth EQUAL). Same uniform blocks, attributes and
// varyings as the GLSL: it pairs with the same pixel shaders, also the general ones (gx2_standin)
namespace GX2::VsDirect {

extern bool g_on;
extern u32 g_cap; // diag (gx2_vsdirect_cap): largest program in bytes, larger ones fall back

/// The shader for this configuration (hash: the pipelines' vertex shader hash), compiled at its
/// first use; nullptr: not covered
GX2VertexShader* Get(u64 hash, const Pica::Shader::Generator::PicaVSConfigState& state,
                     const Pica::Shader::Generator::ExtraVSConfig& extra,
                     const Pica::ShaderSetup& setup);

/// The compiler's totals for the VSPATH line (vertex_path.h)
struct CompileStats {
    u32 compiles;   // programs compiled
    u32 programs;   // distinct microcode programs
    u64 compile_us, compile_max_us;
    u32 fallbacks;  // configurations not covered
    std::string reasons; // ": <reason> <n>, ..." or empty
};
CompileStats GetCompileStats();

} // namespace GX2::VsDirect
