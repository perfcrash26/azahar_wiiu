// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The PICA lookup tables (lighting, fog, procedural texture) as 2D float textures: their
// fixed texel layout, shared by the rasterizer (creation, binding) and texture/lut.cpp (uploads)

#pragma once

#include "common/common_types.h"
#include "video_core/pica/regs_lighting.h"
#include "video_core/renderer_gx2/core/util.h"

namespace GX2 {

// Fixed LUT layout inside the 2D LUT textures (texel offsets, see SyncAndUploadLUTs)
inline constexpr u32 LUT_SIZE = 256;
inline constexpr u32 FOG_LUT_OFFSET = Pica::LightingRegs::NumLightingSampler * LUT_SIZE;
inline constexpr u32 LF_TEXELS = FOG_LUT_OFFSET + 128;
inline constexpr u32 PROCTEX_NOISE_OFFSET = 0;
inline constexpr u32 PROCTEX_COLOR_MAP_OFFSET = 128;
inline constexpr u32 PROCTEX_ALPHA_MAP_OFFSET = 256;
inline constexpr u32 RG_TEXELS = 384;
inline constexpr u32 PROCTEX_LUT_OFFSET = 0;
inline constexpr u32 PROCTEX_DIFF_LUT_OFFSET = 256;
inline constexpr u32 RGBA_TEXELS = 512;
inline constexpr u32 LUT_WIDTH = 1024;

// Like uniform blocks, GX2 reads 32-bit float texels as little-endian words
inline void StoreTexel(u8* dest, const void* source, u32 size) {
    CopySwapped32(dest, source, size);
}

} // namespace GX2
