// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

namespace Common {
class FeatureKeys;
}

namespace GX2 {

/// The GX2 renderer's and video_core's feature switches (hardware vertex shaders, memos, caches,
/// present, debug logs). `gx2`: the GX2 renderer is selected; `battery`: a battery run.
void ApplyKeys(const Common::FeatureKeys& keys, bool gx2, bool battery);

} // namespace GX2
