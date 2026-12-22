// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// The three ways a draw's vertices are shaded, behind one interface (key vspath, path_keys.h):
//   Gx2   PICA vertex program -> GX2 microcode by the direct compiler (gx2_direct/, r700/)
//   Glsl  PICA vertex program -> GLSL (shader generator) -> CafeGLSL, with the pixel shader
//   Cpu   vertices shaded on the CPU; a pass-through vertex shader on the GPU
// Prepare gives a new pipeline its vertex stage, or why it falls back. Binding: GX2 binds both
// stages with the program (Program::Bind); the vertex data of the two GPU paths is bound alike
// (vertex/draw.cpp), the CPU path's by DrawTriangles.

#include <string>
#include <gx2/shaders.h>
#include "common/common_types.h"
#include "video_core/renderer_gx2/vertex/path_keys.h"

namespace Pica {
struct ShaderSetup;
}
namespace Pica::Shader::Generator {
struct PicaVSConfigState;
struct ExtraVSConfig;
} // namespace Pica::Shader::Generator

namespace GX2::Vertex {

/// A PICA vertex program to run on the GPU: its configuration hash, a GLSL generator (called only
/// when no pipeline has it yet; a function reference, no allocation per draw) and the configuration
/// the direct compiler reads
struct GpuProgram {
    u64 hash;
    const void* gen_ctx;
    std::string (*gen_fn)(const void*);
    const Pica::Shader::Generator::PicaVSConfigState* state = nullptr;
    const Pica::Shader::Generator::ExtraVSConfig* extra = nullptr;
    const Pica::ShaderSetup* setup = nullptr;
    std::string Generate() const {
        return gen_fn(gen_ctx);
    }
};

/// Why a path gave no stage of its own
enum class Fallback : u8 {
    None,
    NotCovered, // the direct compiler does not cover the program: the GLSL path takes it
    NoGlsl,     // the generator gave no GLSL: no pipeline (the draw stays on the CPU path)
};

/// A new pipeline's vertex stage
struct Stage {
    Path path = Path::Cpu;
    GX2VertexShader* shader = nullptr; // Gx2: compiled (shared, never freed)
    std::string glsl;                  // Glsl / Cpu: the source compiled with the pixel shader
    Fallback why = Fallback::None;
};

class VertexPath {
public:
    virtual ~VertexPath() = default;
    virtual Path Kind() const = 0;
    /// The stage for `program` (the CPU path ignores it)
    virtual Stage Prepare(const GpuProgram* program) = 0;
};

VertexPath& Gx2DirectPath();
VertexPath& GlslPath();
VertexPath& CpuPath();

/// The vertex stage of a new pipeline: the CPU path's for CPU-shaded draws (program == nullptr),
/// else the direct compiler's where it is on and covers the program, else the GLSL path's
Stage Prepare(const GpuProgram* program);

/// The pass-through vertex shader of CPU-shaded draws (GLSL, with the preamble)
const std::string& CpuPassThroughGlsl();

/// Draws by the path that shaded their vertices, and when a vertex shader was last compiled
struct Stats {
    u64 direct_draws, glsl_draws, cpu_draws;
    u64 gs_draws; // gsgpu: geometry-shader draws on the GPU (VS + GS shaders)
    u64 last_vs_ms; // system time of the last vertex compile, either compiler
};
extern Stats g_stats;

/// Counts and timings that only feed log lines added since Exp5 (gsgpu, vtxwordfetch): compiled out
/// of the Exp release build (CITRA_WIIU_RELEASE), whose log lines are compiled out too
#ifdef CITRA_WIIU_RELEASE
constexpr bool kLogCounts = false;
#else
constexpr bool kLogCounts = true;
#endif

/// The VSPATH line (with SHSTAT), when anything changed since the last one
void LogStats();

} // namespace GX2::Vertex
