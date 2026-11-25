// Copyright 2017 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <functional>
#include <string>
#include "video_core/pica/shader_setup.h"

namespace Pica::Shader::Generator::GLSL {

using RegGetter = std::function<std::string(u32)>;

std::string DecompileProgram(const Pica::ProgramCode& program_code,
                             const Pica::SwizzleData& swizzle_data, u32 main_offset,
                             const RegGetter& inputreg_getter, const RegGetter& outputreg_getter,
                             bool sanitize_mul);

/// GX2: forward-only jumps as guarded blocks instead of the while/switch jump table
void SetFlatJumps(bool on);
/// GX2: relative uniform reads as a clamped direct index (A/B)
void SetClampedOffsets(bool on);
/// GX2: sanitize_mul as one select (same result; avoids a CafeGLSL miscompile)
void SetSingleSelectMul(bool on);

} // namespace Pica::Shader::Generator::GLSL
