// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include "common/common_types.h"
#include "video_core/renderer_gx2/diag/displaylist.h"

namespace GX2DL {

/// gx2_displaylists (stable name; 0 = every GX2 command straight into the command buffer, the
/// path before I8): read at every draw, so a run-time switch takes effect at the next draw (an
/// open list is closed by the next cut either way)
extern bool g_on;
/// gx2_displaylists (on / off), gx2_dl_sqcfg (0 off, 1 changes = decided, 2 every; diag),
/// gx2_dl_draws (draws a list, 1-64, default 32; diag)
void Configure(bool on, u32 sq_mode, u32 max_draws);
/// GPU thread, before a draw's GX2 state: open a list or place the SQ packet. false: not recording
bool BeforeDraw(const DrawKey& key);
/// End and call the open list (GPU thread only; no-op otherwise)
void Cut(u32 why);
/// Frame end: cut + the DLIST line every 120 frames
void TickFrame();

} // namespace GX2DL
