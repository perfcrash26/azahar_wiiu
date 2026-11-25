// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <string>
#include <vector>
#include "common/common_types.h"
#include "video_core/renderer_gx2/gx2_util.h"

namespace GX2::AsyncCompile {

/// Off by default (battery runs stay deterministic); the frontend turns it on for play.
void SetEnabled(bool enabled);
bool Enabled();

struct Done {
    u64 key;
    Program program; // empty on failure
    std::string log;
};

/// Queues a CafeGLSL compile on the compile thread (core 0).
void Submit(u64 key, std::string vertex_source, std::string pixel_source);
/// Finished compiles since the last call (emulation thread).
std::vector<Done> Collect();

} // namespace GX2::AsyncCompile
