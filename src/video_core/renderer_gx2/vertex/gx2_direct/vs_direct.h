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
namespace i9 {
struct VsInput;
struct GsInput;
} // namespace i9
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
extern u32 g_dump; // diag (vsdump): VSDUMP lines, 1 = configurations not covered, 2 = all
/// vsloop (default 0): programs with a jump back at the main level compiled as a dispatch loop
/// (r700/picavs.h Compiler::loops; Luigi's Mansion DM) instead of falling back to GLSL
extern bool g_loops;

/// The shader for this configuration (hash: the pipelines' vertex shader hash), compiled at its
/// first use; nullptr: not covered
GX2VertexShader* Get(u64 hash, const Pica::Shader::Generator::PicaVSConfigState& state,
                     const Pica::Shader::Generator::ExtraVSConfig& extra,
                     const Pica::ShaderSetup& setup);

/// gsgpu: the PICA VS and a point-mode GS in one shader (gs_route.h), drawn instanced with its
/// index list (corners, u16 in GPU memory); uniform block 2 = gs_pica_data
struct GsShader {
    GX2VertexShader* shader;
    u16* indices;
    u32 num_indices;
    u32 corners;
};
constexpr u32 GsPicaBlock = 2;

/// A pair compiled before (known = true; nullptr: not covered), or known = false
const GsShader* FindGs(u64 key, bool& known);
/// Compiles the pair now and keeps it, also as the vertex stage of `key` for Get (pipelines);
/// nullptr: not covered (the reason goes to the VSPATH line)
const GsShader* AddGs(u64 key, const i9::VsInput& vs, const i9::GsInput& gs, u64 vs_program,
                      u64 gs_program);

/// The compiler's totals for the VSPATH line (vertex_path.h)
struct CompileStats {
    u32 compiles;   // programs compiled
    u32 programs;   // distinct microcode programs
    u64 compile_us, compile_max_us;
    u32 fallbacks;  // configurations not covered
    std::string reasons; // ": <reason> <n>, ..." or empty
    u32 gs_compiles, gs_fallbacks; // gsgpu: VS + GS pairs compiled / not covered
    std::string gs_reasons;
};
CompileStats GetCompileStats();

} // namespace GX2::VsDirect
