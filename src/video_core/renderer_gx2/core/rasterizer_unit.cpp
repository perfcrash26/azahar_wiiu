// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// One translation unit for the rasterizer, its CPU-vertex path, present and their diag:
// The build has no LTO: per-draw and per-vertex steps must share a translation unit to inline.
// The parts are listed in src/video_core/CMakeLists.txt as HEADER_FILE_ONLY (compiled here only).

#include "video_core/renderer_gx2/core/rasterizer.cpp"
#include "video_core/renderer_gx2/vertex/cpu/draw.cpp"
#include "video_core/renderer_gx2/present/display.cpp"
#include "video_core/renderer_gx2/present/transfer.cpp"
#include "video_core/renderer_gx2/diag/draw_log.cpp"
