// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// Debug output of the GPU vertex paths (keys glsldump, glslvar, vsdbg; HWVSRES, HWVSIN, REPACK and
// VSDBG lines). One call each from vertex/; nothing here changes what is drawn except a glslvar /
// override file replacing a vertex shader's GLSL.

#include <array>
#include <string>
#include <gx2/shaders.h>
#include "common/common_types.h"

namespace Pica {
struct RegsInternal;
struct ShaderSetup;
} // namespace Pica

namespace GX2::VertexDebug {

/// glsldump / glslvar: `source` (generated GLSL, without the preamble) replaced by a hand-edited
/// override file if there is one, and written to <SD folder>/glsl/ with glsldump
std::string GlslOverride(std::string source, Pica::ShaderSetup& setup, u64 vs_hash, bool lit);

/// HWVSRES: GPRs and stack of each vertex shader (first 200)
void LogShaderResources(const GX2VertexShader* vs, Pica::ShaderSetup& setup);

/// glsldump: HWVSIN, how each input register is fed (a few times per program)
void LogInputs(const Pica::RegsInternal& regs, Pica::ShaderSetup& setup,
               const std::array<s32, 16>& source_attr);

/// glsldump: REPACK, a repacked loader's layout (once per distinct layout)
void LogRepack(u32 byte_count, u32 stride, bool gather, const GX2AttribStream* streams,
               const u32* source_offset, const u32* stream_bytes, u32 n);

/// vsdbg=<program hash>: constants, indices and the first input of that program's first 24 draws
/// (vsdbgb0=1: only draws with bool uniform 0 set)
struct DrawInfo {
    u32 count;
    bool is_indexed;
    u32 index_min, index_max;
    bool gather;
    bool index_u16;
    const u8* index_source;
    const u8* (*vertex)(const void* ctx, u32 index); // loader 0's vertex `index`
    const void* ctx;
    u32 byte_count; // loader 0's vertex size
};
void LogProgramDraw(Pica::ShaderSetup& setup, u64 program, bool b0_only, const DrawInfo& draw);

} // namespace GX2::VertexDebug
