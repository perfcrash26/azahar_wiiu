// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <gx2/shaders.h>
#include "common/common_types.h"

namespace GX2::Standin {

/// 0 off; 1: draws whose vertex shader is ready use a general pixel shader while their own one
/// compiles; 2: also draws whose vertex shader is compiling, shaded on the CPU (gx2_standin=)
extern u32 g_standin;
/// gx2_standin_rt (default on; 0 = before): a draw into a colour or depth target whose address was
/// sampled as a texture before (render to texture, Pokemon OR's depth read as RGBA8 for outlines)
/// waits for its own shaders instead of a general pixel shader or a skip. Read per draw
extern bool g_rt_wait;
/// gx2_standin_log=1 (diag): an STLOG line per stand-in or skipped draw (its targets), an STREAD
/// line when a texture read hits a target such a draw wrote (first 4000 lines)
extern bool g_log;

/// The embedded general pixel shader of a variant, made on first use (never freed)
GX2PixelShader* PixelShader(int variant);

/// gx2_standin_check=1 (diag): compiles the 6 variants in the app and compares them with the
/// embedded ones (registers, program, tables); STANDINCHK lines
void Check();

} // namespace GX2::Standin
