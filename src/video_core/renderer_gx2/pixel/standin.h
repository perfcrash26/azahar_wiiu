// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <string>
#include "common/common_types.h"

namespace Pica::Shader {
struct FSConfig;
}

// gx2_standin: one of 6 general pixel shaders (they read the PICA fixed-function configuration as
// data) draws while the specialised pixel shader of a pipeline is still compiling. They are
// compiled offline (wiiu/tests/host/tools/standin_gen.cpp) and embedded (pixel/standin_ps.inc). On the console they
// cost 8-48x more per pixel than a specialised shader (gxlab kubcv, 2026-12-16), so they only fill
// the gap. This file is portable (x86 unit test: wiiu/tests/host/gx2/standin_test.cpp).
// Covered: 6 TEV stages (all sources, modifiers, operations, scales, combiner buffer), alpha test,
// scissor, depth and W buffering, fog, fragment lighting with 0-2 lights and every LUT, bump maps.
// Not covered (Unsupported() names why; the draw is skipped as before): cube / projection / shadow
// textures, shadow rendering, gas, shadow attenuation, over 2 lights, proctex, min / max blend
// emulation, the logic ops the fragment shader emulates.
namespace GX2::Standin {

constexpr int NumVariants = 6; // (2, 4, 6 TEV stages) x (no lighting, lighting)
constexpr int kStages = 6, kLights = 2;
// Block layout (std140, all ivec4 / vec4): see kubHeader in the .cpp
constexpr int kStageVec4 = 5;  // csrc, asrc, cmod, amod, op
constexpr int kLightVec4 = 14; // f, off0, off1, in0, in1, sc0, sc1, spec0, spec1, diffuse, ambient,
                               // position, spot, atten
constexpr int kBlockVec4 = 4 + kStages * kStageVec4 + kLights * kLightVec4;
constexpr int kBlockWords = kBlockVec4 * 4;

/// Why the general shaders don't cover this configuration (nullptr: covered)
const char* Unsupported(const Pica::Shader::FSConfig& config);
/// The variant (0-5) for a covered configuration
int Pick(const Pica::Shader::FSConfig& config);
/// The configuration block of a draw, host-order words. fs_uniform_data: the FSUniformData block
/// the specialised shader gets (the lights it uses are copied from there)
void Fill(const Pica::Shader::FSConfig& config, const void* fs_uniform_data, u32 out[kBlockWords]);
/// GLSL of a variant
std::string Source(int variant);

/// TEV stages up to the last one that does something / lights used (0: lighting off)
int ActiveStages(const Pica::Shader::FSConfig& config);
int Lights(const Pica::Shader::FSConfig& config);

} // namespace GX2::Standin
