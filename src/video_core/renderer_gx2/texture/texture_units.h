// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Texture unit binding rules of RasterizerGX2::SyncTextureUnits: pure, host unit test
// wiiu/tests/host/gx2/texture_rules_test.cpp.
#pragma once

#include "common/common_types.h"

namespace GX2 {

/// gx2_cubemap: a cube texture on unit 0 (the only unit that can hold one) binds as a GX2 cube
/// texture of its six faces; off, it stays a null texture (FE Echoes sky)
constexpr bool BindsCubeTexture(u32 unit, bool cube_type, bool cubemap) {
    return unit == 0 && cube_type && cubemap;
}

} // namespace GX2
