// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <functional>
#include <string>
#include <vector>
#include "common/common_types.h"
#include "video_core/renderer_gx2/core/util.h"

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
/// gx2_psfirst (default 0): 1 = queued pixel shaders compile before vertex shaders (tens of ms each on
/// the console, they waited behind vertex shaders of 1-2 s)
extern bool g_pixel_first;
/// Queues one stage's compile (gx2_psshare); vertex stages run before everything else queued, or
/// after it (gx2_psfirst)
void SubmitStage(bool vertex, std::function<void()> job);
/// Whether this is the compile thread
bool OnThread();
/// Finished compiles since the last call (emulation thread).
std::vector<Done> Collect();

} // namespace GX2::AsyncCompile
