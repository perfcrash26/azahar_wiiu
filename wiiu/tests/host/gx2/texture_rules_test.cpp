// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// gx2_cubemap (renderer_gx2/texture/texture_units.h) and gx2_shadowlit
// (shader/generator/glsl_shadow_lookup.h) decisions.
#include <catch2/catch_test_macros.hpp>
#include "video_core/renderer_gx2/texture/texture_units.h"
#include "video_core/shader/generator/glsl_shadow_lookup.h"

using Pica::Shader::Generator::GLSL::ShadowLookup;
using Pica::Shader::Generator::GLSL::ShadowLookupFor;
using TextureType = Pica::TexturingRegs::TextureConfig::TextureType;

TEST_CASE("gx2_cubemap: a cube texture on unit 0 binds as a cube", "[gx2][cubemap]") {
    CHECK(GX2::BindsCubeTexture(0, true, true));
    CHECK_FALSE(GX2::BindsCubeTexture(0, true, false)); // gx2_cubemap=0: null texture as before
    CHECK_FALSE(GX2::BindsCubeTexture(0, false, true));
    for (u32 unit = 1; unit < 3; unit++)
        CHECK_FALSE(GX2::BindsCubeTexture(unit, true, true));
}

TEST_CASE("gx2_shadowlit: shadow lookups read as lit instead of image units", "[gx2][shadowlit]") {
    for (const auto t : {TextureType::Shadow2D, TextureType::ShadowCube}) {
        CHECK(ShadowLookupFor(t, true) == ShadowLookup::Lit);
        CHECK(ShadowLookupFor(t, false) == ShadowLookup::ImageUnits);
    }
    for (const auto t : {TextureType::Texture2D, TextureType::TextureCube, TextureType::Projection2D,
                         TextureType::Disabled})
        for (const bool lit : {false, true})
            CHECK(ShadowLookupFor(t, lit) == ShadowLookup::None);
}
