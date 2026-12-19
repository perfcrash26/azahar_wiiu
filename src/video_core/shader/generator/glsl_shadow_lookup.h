// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// How the fragment shader generator implements shadow texture lookups (gx2_shadowlit): pure rule,
// host unit test wiiu/tests/host/gx2/texture_rules_test.cpp.
#pragma once

#include "video_core/pica/regs_texturing.h"

namespace Pica::Shader::Generator::GLSL {

enum class ShadowLookup {
    None,       // texture 0 is not a shadow texture
    ImageUnits, // upstream: r32ui images per face
    Lit,        // gx2_shadowlit: GX2 has no image units, every lookup is "not in shadow"
};

constexpr ShadowLookup ShadowLookupFor(TexturingRegs::TextureConfig::TextureType texture0,
                                       bool shadow_lit) {
    using TextureType = TexturingRegs::TextureConfig::TextureType;
    if (texture0 != TextureType::Shadow2D && texture0 != TextureType::ShadowCube)
        return ShadowLookup::None;
    return shadow_lit ? ShadowLookup::Lit : ShadowLookup::ImageUnits;
}

} // namespace Pica::Shader::Generator::GLSL
