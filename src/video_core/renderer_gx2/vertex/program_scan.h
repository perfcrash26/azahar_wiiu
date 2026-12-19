// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

// What a PICA vertex program does that decides its vertex path (cached per program hash)

namespace Pica {
struct ShaderSetup;
}

namespace GX2::Vertex {

/// The program uses address registers (MOVA or LOOP)
bool UsesAddressRegisters(Pica::ShaderSetup& setup);

/// Nested indexed uniform reads: a MOVA whose value came (through temporaries) from a uniform
/// read with an address register, so one indexed read picks the index of the next. SM3DL's and
/// NSMB2's text shaders pick each glyph's uniforms this way; on the console GX2 (CafeGLSL / R700)
/// draws some glyphs wrong or not at all, while the CPU path and Cemu are right. Logs HWNEST once
/// per program.
bool UsesNestedIndexing(Pica::ShaderSetup& setup);

} // namespace GX2::Vertex
